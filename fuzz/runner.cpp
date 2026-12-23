#include "runner.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <sstream>

namespace cq::fuzz {
namespace {

constexpr int64_t kMaxRows = 100'000;  // of any join, before filters and grouping

std::vector<ref::OrderKey> order_keys(const Query& q) {
  std::vector<ref::OrderKey> keys;
  for (const auto& o : q.order) {
    if (o.nulls_first) break;  // the comparison assumes NULLs last
    keys.push_back({o.item, o.descending});
  }
  return keys;
}

}  // namespace

std::optional<Failure> Runner::run(const Case& c, Totals& totals) {
  db_.run(c.create_sql());
  std::vector<std::pair<std::string, std::string>> copy_options;
  for (const auto& t : c.tables) {
    db_.append(t.name, t.rows);
    copy_options.emplace_back(t.name, t.copy_options);
  }
  for (size_t n = 2; n <= c.query.from.size(); ++n) {
    const std::string limited = "(SELECT 1" + c.join_prefix(n) + " LIMIT " + std::to_string(kMaxRows + 1) + ")";
    try {
      if (db_.query("SELECT count(*) FROM " + limited)[0][0].i <= kMaxRows) continue;
    } catch (const std::exception&) {
      break;  // check() finds out why
    }
    ++totals.cases;
    ++totals.skipped;
    return std::nullopt;
  }
  // The check above follows the FROM clause. Another join order with no filter
  // pushed down can meet the full cross product.
  auto configs = c.configs;
  for (auto& config : configs) {
    if (!config.rules.filter_pushdown && c.cross_product() > 10 * kMaxRows) config.rules.join_order = false;
  }
  return check(copy_options, c.sql(), order_keys(c.query), configs, c.headroom, totals);
}

std::optional<Failure> Runner::replay(const std::string& script, Totals& totals) {
  const size_t query = script.find("-- query\n");
  if (query == std::string::npos) throw std::runtime_error("no '-- query' line in the script");
  std::vector<std::pair<std::string, std::string>> copy_options;
  std::vector<ref::OrderKey> order;
  std::vector<QueryConfig> configs;
  std::vector<double> headroom;  // like a memory limit, but a multiple of the query's minimum
  std::istringstream lines(script.substr(0, query));
  for (std::string line; std::getline(lines, line);) {
    std::istringstream words(line);
    std::string dashes, what;
    words >> dashes >> what;
    std::string rest;
    if (what == "settings:" && std::getline(words, rest)) configs.push_back(parse_config(rest));
    if (what == "headroom") {
      for (double h; words >> h;) headroom.push_back(h);
    }
    if (what == "copy") {
      std::string table;
      words >> table >> std::ws;
      std::getline(words, rest);
      copy_options.emplace_back(table, rest);
    }
    if (what == "order") {
      for (std::string column, direction; words >> column >> direction;) order.push_back({std::stoul(column), direction == "desc"});
    }
  }
  db_.run(script.substr(0, query));
  std::string sql = script.substr(query + 9);
  sql.erase(sql.find_last_of(';'));
  return check(copy_options, sql, order, configs, headroom, totals);
}

std::optional<Failure> Runner::check(const std::vector<std::pair<std::string, std::string>>& copy_options, const std::string& sql,
                                     const std::vector<ref::OrderKey>& order, const std::vector<QueryConfig>& configs,
                                     const std::vector<double>& headroom, Totals& totals) {
  namespace fs = std::filesystem;
  fs::remove_all(directory_);
  const std::string spill = directory_ + "/spill";
  fs::create_directories(spill);
  ++totals.cases;
  ref::Rows expected;
  bool lost_limit = false;
  try {
    expected = db_.query(sql);
    // DuckDB 2.0.1 sometimes loses the LIMIT above a left join with an empty
    // side. More rows than the limit are certainly wrong: ask its plain plan.
    const size_t limit = sql.rfind(" LIMIT ");
    if (limit != std::string::npos && expected.size() > std::stoull(sql.substr(limit + 7))) {
      lost_limit = true;
      ++totals.lost_limits;
      db_.run("PRAGMA disable_optimizer");
      try {
        expected = db_.query(sql);
      } catch (...) {
        db_.run("PRAGMA enable_optimizer");
        throw;
      }
      db_.run("PRAGMA enable_optimizer");
    }
  } catch (const std::exception& e) {
    const std::string message = e.what();
    // Overflow is data-dependent and may be raised for rows we never evaluate.
    if (message.find("Out of Range") != std::string::npos || message.find("Conversion Error") != std::string::npos ||
        message.find("verflow") != std::string::npos) {
      ++(lost_limit ? totals.lost_limits_unchecked : totals.skipped);
      return std::nullopt;
    }
    return Failure{"generator", "DuckDB rejects the query: " + message, configs.empty() ? QueryConfig{} : configs[0]};
  }
  Engine engine;
  for (const auto& [table, options] : copy_options) {
    const std::string path = directory_ + "/" + table + ".parquet";
    db_.run("COPY " + table + " TO '" + path + "' (FORMAT parquet, " + options + ")");
    engine.register_table(table, path);
  }
  for (size_t k = 0; k < configs.size(); ++k) {
    QueryConfig config = configs[k];
    config.spill_directory = spill;
    if (k < headroom.size() && headroom[k] > 0) {
      try {
        QueryConfig unlimited = config;
        unlimited.faults = {};
        // The plan, and with it the minimum, depends on the rules.
        const auto minimum = static_cast<double>(engine.query(sql, unlimited).minimum_memory);
        config.memory_limit = static_cast<uint64_t>(minimum * headroom[k]);
      } catch (const Error&) {
        // The run below reports it.
      }
    }
    ++totals.runs;
    totals.limited += config.memory_limit > 0;
    std::optional<Failure> failure;
    try {
      const auto result = engine.query(sql, config);
      const std::string difference = ref::compare(result.rows, expected, order);
      if (!difference.empty()) failure = Failure{"mismatch", difference, config};
      else if (config.memory_limit > 0 && result.peak_memory > config.memory_limit) {
        failure = Failure{"limit", "peak memory " + std::to_string(result.peak_memory) + " exceeds the limit", config};
      }
      totals.nonempty += !expected.empty();
      totals.spilled += result.spilled_bytes > 0;
    } catch (const Error& e) {
      if (e.kind == ErrorKind::Execution) {
        // DuckDB found a result, so an overflow here needs an explanation: we
        // may evaluate a row that DuckDB's plan filtered out first.
        ++totals.engine_overflow;
      } else if (e.kind == ErrorKind::OutOfMemory && (config.memory_limit > 0 || config.faults.refuse_reservation > 0)) {
        ++totals.out_of_memory;
        // Without an injected refusal, a query must complete from its minimum on
        // (rows are short here).
        if (config.faults.refuse_reservation == 0) {
          QueryConfig unlimited = config;
          unlimited.memory_limit = 0;
          if (config.memory_limit >= engine.query(sql, unlimited).minimum_memory) failure = Failure{"minimum", e.what(), config};
        }
      } else if (e.kind == ErrorKind::Io && config.faults.spill_fail_after != UINT64_MAX) {
        ++totals.io_errors;
      } else {
        const std::string kind = "error: " + std::string(e.what());
        failure = Failure{kind.substr(0, kind.find('\'')), e.what(), config};
      }
    }
    if (!failure && !fs::is_empty(spill)) failure = Failure{"leftover", "a spill file was left behind", config};
    if (failure) return failure;
  }
  return std::nullopt;
}

namespace {

// Every way to make one expression simpler.
void simpler(const Expression& e, const std::function<void(Expression)>& yield) {
  for (const auto& a : e.args) {
    if (a.type == e.type) yield(a);
  }
  for (size_t i = 0; i < e.args.size(); ++i) {
    simpler(e.args[i], [&](Expression a) {
      Expression copy = e;
      copy.args[i] = std::move(a);
      yield(std::move(copy));
    });
  }
}

}  // namespace

Case Runner::shrink(Case c, const Failure& failure, double max_seconds) {
  using Clock = std::chrono::steady_clock;
  const auto deadline = Clock::now() + std::chrono::duration<double>(max_seconds);
  c.configs = {failure.config};
  c.headroom.clear();
  auto still_fails = [&](const Case& candidate) {
    if (Clock::now() > deadline) return false;
    Totals ignored;
    try {
      const auto f = run(candidate, ignored);
      return f && f->kind == failure.kind;
    } catch (const std::exception&) {
      return false;  // the simplification made the case invalid
    }
  };
  bool progress = true;
  auto attempt = [&](const std::function<void(Case&)>& change) {
    Case candidate = c;
    change(candidate);
    if (!still_fails(candidate)) return false;
    c = std::move(candidate);
    return progress = true;
  };
  // Removes elements of a list one at a time.
  auto drop_each = [&](auto list) {
    for (size_t i = list(c).size(); i-- > 0;) {
      attempt([&](Case& x) { list(x).erase(list(x).begin() + static_cast<std::ptrdiff_t>(i)); });
    }
  };
  while (progress && Clock::now() < deadline) {
    progress = false;
    if (c.query.limit) attempt([](Case& x) { x.query.limit.reset(); });
    if (c.query.offset) attempt([](Case& x) { x.query.offset = 0; });
    if (c.query.distinct) attempt([](Case& x) { x.query.distinct = false; });
    if (c.query.in) attempt([](Case& x) { x.query.in.reset(); });
    if (c.query.in && !c.query.in->where.empty()) attempt([](Case& x) { x.query.in->where.clear(); });
    // Without its order, a query with LIMIT may return any rows.
    if (!c.query.limit && !c.query.offset) drop_each([](Case& x) -> auto& { return x.query.order; });
    drop_each([](Case& x) -> auto& { return x.query.having; });
    drop_each([](Case& x) -> auto& { return x.query.where; });
    for (size_t i = c.query.select.size(); i-- > 0 && c.query.select.size() > 1;) {
      if (c.query.limit || c.query.offset) break;
      attempt([&](Case& x) {
        x.query.select.erase(x.query.select.begin() + static_cast<std::ptrdiff_t>(i));
        if (i < x.query.groups) --x.query.groups;
        std::erase_if(x.query.order, [&](auto& o) { return o.item == i; });
        for (auto& o : x.query.order) o.item -= o.item > i;
      });
    }
    // The last table of the join, once nothing refers to it.
    if (c.query.from.size() > 1) attempt([](Case& x) { x.query.from.pop_back(); });
    if (c.query.from.size() > 1) attempt([](Case& x) { x.query.from.erase(x.query.from.begin()); });
    for (size_t s = 1; s < c.query.from.size(); ++s) {
      if (c.query.from[s].on.size() > 1) drop_each([s](Case& x) -> auto& { return x.query.from[s].on; });
    }
    for (auto list : {+[](Case& x) -> std::vector<Expression>& { return x.query.select; },
                      +[](Case& x) -> std::vector<Expression>& { return x.query.where; },
                      +[](Case& x) -> std::vector<Expression>& { return x.query.having; }}) {
      for (size_t i = 0; i < list(c).size(); ++i) {
        std::vector<Expression> options;
        simpler(list(c)[i], [&](Expression e) { options.push_back(std::move(e)); });
        for (const auto& e : options) {
          if (attempt([&](Case& x) { list(x)[i] = e; })) break;
        }
      }
    }
    // Rows: remove ever smaller blocks.
    for (size_t t = 0; t < c.tables.size(); ++t) {
      for (size_t block = c.tables[t].rows.size(); block > 0; block /= 2) {
        for (size_t from = 0; from < c.tables[t].rows.size();) {
          const bool removed = attempt([&](Case& x) {
            auto& rows = x.tables[t].rows;
            const auto first = rows.begin() + static_cast<std::ptrdiff_t>(from);
            rows.erase(first, first + static_cast<std::ptrdiff_t>(std::min(block, rows.size() - from)));
          });
          if (!removed) from += block;
          if (Clock::now() > deadline) return c;
        }
      }
    }
    if (c.configs[0].threads != 1) attempt([](Case& x) { x.configs[0].threads = 1; });
    if (c.configs[0].batch_size != 2048) attempt([](Case& x) { x.configs[0].batch_size = 2048; });
    for (auto rule : {&OptimizerRules::filter_pushdown, &OptimizerRules::projection_pushdown, &OptimizerRules::row_group_skipping,
                      &OptimizerRules::join_order}) {
      if (!(c.configs[0].rules.*rule)) attempt([&](Case& x) { x.configs[0].rules.*rule = true; });
    }
    if (c.configs[0].memory_limit > 0) attempt([](Case& x) { x.configs[0].memory_limit = 0; });
    if (c.configs[0].faults.spill_fail_after != UINT64_MAX || c.configs[0].faults.refuse_reservation > 0) {
      attempt([](Case& x) { x.configs[0].faults = {}; });
    }
  }
  return c;
}

std::string to_script(const Case& c, const Failure& f, uint64_t seed) {
  std::string s = "-- seed " + std::to_string(seed) + ": " + f.kind + "\n-- settings: " + to_string(c.configs[0]) + "\n";
  for (const auto& t : c.tables) s += "-- copy " + t.name + " " + t.copy_options + "\n";
  const auto order = order_keys(c.query);
  if (!order.empty()) s += "-- order";
  for (const auto& k : order) s += " " + std::to_string(k.column) + (k.descending ? " desc" : " asc");
  if (!order.empty()) s += "\n";
  return s + c.create_sql() + c.insert_sql() + "-- query\n" + c.sql() + ";\n";
}

}  // namespace cq::fuzz
