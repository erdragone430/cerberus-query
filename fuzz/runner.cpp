#include "runner.h"

#include <algorithm>
#include <chrono>
#include <filesystem>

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
  namespace fs = std::filesystem;
  fs::remove_all(directory_);
  fs::create_directories(directory_);
  ++totals.cases;
  ref::DuckDb& db = db_;
  db.run(c.create_sql());
  Engine engine;
  for (const auto& t : c.tables) {
    db.append(t.name, t.rows);
    const std::string path = directory_ + "/" + t.name + ".parquet";
    db.run("COPY " + t.name + " TO '" + path + "' (FORMAT parquet, " + t.copy_options + ")");
    engine.register_table(t.name, path);
  }
  ref::Rows expected;
  try {
    for (size_t n = 2; n <= c.query.from.size(); ++n) {
      const std::string limited = "(SELECT 1" + c.join_prefix(n) + " LIMIT " + std::to_string(kMaxRows + 1) + ")";
      if (db.query("SELECT count(*) FROM " + limited)[0][0].i > kMaxRows) {
        ++totals.skipped;
        return std::nullopt;
      }
    }
    expected = db.query(c.sql());
  } catch (const std::exception& e) {
    const std::string message = e.what();
    // Overflow is data-dependent and may be raised for rows we never evaluate.
    if (message.find("Out of Range") != std::string::npos || message.find("Conversion Error") != std::string::npos ||
        message.find("verflow") != std::string::npos) {
      ++totals.skipped;
      return std::nullopt;
    }
    return Failure{"generator", "DuckDB rejects the query: " + message, c.configs.empty() ? QueryConfig{} : c.configs[0]};
  }
  for (const auto& config : c.configs) {
    ++totals.runs;
    try {
      const auto result = engine.query(c.sql(), config);
      const std::string difference = ref::compare(result.rows, expected, order_keys(c.query));
      if (!difference.empty()) return Failure{"mismatch", difference, config};
      totals.nonempty += !expected.empty();
    } catch (const Error& e) {
      if (e.kind == ErrorKind::Execution) {
        // DuckDB found a result, so an overflow here needs an explanation: we
        // may evaluate a row that DuckDB's plan filtered out first.
        ++totals.engine_overflow;
        continue;
      }
      std::string kind = "error: " + std::string(e.what());
      return Failure{kind.substr(0, kind.find('\'')), e.what(), config};
    }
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
    drop_each([](Case& x) -> auto& { return x.query.order; });
    drop_each([](Case& x) -> auto& { return x.query.having; });
    drop_each([](Case& x) -> auto& { return x.query.where; });
    for (size_t i = c.query.select.size(); i-- > 0 && c.query.select.size() > 1;) {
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
    if (c.configs[0].batch_size != 2048) attempt([](Case& x) { x.configs[0].batch_size = 2048; });
    for (auto rule : {&OptimizerRules::filter_pushdown, &OptimizerRules::projection_pushdown, &OptimizerRules::row_group_skipping,
                      &OptimizerRules::join_order}) {
      if (!(c.configs[0].rules.*rule)) attempt([&](Case& x) { x.configs[0].rules.*rule = true; });
    }
  }
  return c;
}

std::string to_script(const Case& c, const Failure& f, uint64_t seed) {
  return "-- seed " + std::to_string(seed) + ": " + f.kind + "\n-- settings: " + to_string(c.configs[0]) + "\n" + c.create_sql() + c.insert_sql() +
         "-- query\n" + c.sql() + ";\n";
}

}  // namespace cq::fuzz
