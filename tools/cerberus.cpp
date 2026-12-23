// Command line front end. See usage().
#include <fstream>
#include <iostream>
#include <iterator>

#include "cerberus/engine.h"
#include "memory/memory_manager.h"

namespace {

// The largest resident memory so far. Not from getrusage: that number survives
// exec, so it includes the program that started this one.
uint64_t process_peak() {
  std::ifstream status("/proc/self/status");
  for (std::string line; std::getline(status, line);) {
    if (line.starts_with("VmHWM:")) return std::stoull(line.substr(6)) * 1024;
  }
  return 0;
}

int usage() {
  std::cerr << "usage: cerberus [options] [SQL]\n"
               "Runs one query over Parquet files; reads it from standard input if not given.\n"
               "  --data DIR          register every DIR/*.parquet as a table (default: .)\n"
               "  --table NAME=FILE   register one table\n"
               "  --batch-size N      rows per batch (default: 2048)\n"
               "  --threads N         at most (default: one per hardware thread)\n"
               "  --memory-limit SIZE such as 64MB (default: unlimited)\n"
               "  --spill-dir DIR     where temporary files go (default: the system's)\n"
               "  --without RULE      turn off an optimizer rule: filter_pushdown, projection_pushdown,\n"
               "                      row_group_skipping or join_order (can be repeated)\n"
               "  --trace FILE        write time, tracked memory, process memory and spilled bytes as CSV\n"
               "  --quiet             print only the statistics\n";
  return 2;
}

}  // namespace

int main(int argc, char** argv) {
  std::string sql, data;
  std::vector<std::pair<std::string, std::string>> tables;
  cq::QueryConfig config;
  bool quiet = false;
  std::ofstream trace;
  try {
    for (int i = 1; i < argc; ++i) {
      const std::string arg = argv[i];
      auto value = [&]() -> std::string {
        if (++i >= argc) throw cq::Error(cq::ErrorKind::InvalidSql, arg + " needs a value");
        return argv[i];
      };
      if (arg == "--data") data = value();
      else if (arg == "--table") {
        const std::string t = value();
        const size_t eq = t.find('=');
        if (eq == std::string::npos) return usage();
        tables.emplace_back(t.substr(0, eq), t.substr(eq + 1));
      } else if (arg == "--batch-size") config.batch_size = static_cast<uint32_t>(std::stoul(value()));
      else if (arg == "--threads") config.threads = static_cast<uint32_t>(std::stoul(value()));
      else if (arg == "--memory-limit") config.memory_limit = cq::parse_bytes(value());
      else if (arg == "--trace") {
        trace.open(value());
        if (!trace) throw cq::Error(cq::ErrorKind::Execution, std::string("cannot write ") + argv[i]);
      }
      else if (arg == "--spill-dir") config.spill_directory = value();
      else if (arg == "--without") {
        const std::string rule = value();
        if (rule == "filter_pushdown") config.rules.filter_pushdown = false;
        else if (rule == "projection_pushdown") config.rules.projection_pushdown = false;
        else if (rule == "row_group_skipping") config.rules.row_group_skipping = false;
        else if (rule == "join_order") config.rules.join_order = false;
        else return usage();
      } else if (arg == "--quiet") quiet = true;
      else if (arg.starts_with("--") || !sql.empty()) return usage();
      else sql = arg;
    }
    if (sql.empty()) sql.assign(std::istreambuf_iterator<char>(std::cin), {});

    if (trace.is_open()) {
      trace << "seconds,tracked,process,spilled\n";
      config.on_progress = [&](const cq::Progress& p) {
        uint64_t total = 0, resident = 0;
        std::ifstream("/proc/self/statm") >> total >> resident;
        trace << p.seconds << "," << p.tracked_memory << "," << resident * 4096 << "," << p.spilled_bytes << "\n";
      };
    }
    cq::Engine engine;
    if (!data.empty() || tables.empty()) engine.register_directory(data.empty() ? "." : data);
    for (const auto& [name, file] : tables) engine.register_table(name, file);
    const cq::QueryResult r = engine.query(sql, config);
    if (!quiet) {
      for (size_t c = 0; c < r.columns.size(); ++c) std::cout << (c ? "|" : "") << r.columns[c].name;
      std::cout << "\n";
      for (const auto& row : r.rows) {
        for (size_t c = 0; c < row.size(); ++c) std::cout << (c ? "|" : "") << row[c].to_string();
        std::cout << "\n";
      }
    }
    if (!std::cout.flush() || !trace.flush()) throw cq::Error(cq::ErrorKind::Execution, "cannot write the output");
    std::cerr << r.rows.size() << " rows, " << r.seconds << " s, " << r.threads << " threads, peak memory " << r.peak_memory << " bytes, spilled " << r.spilled_bytes
              << " bytes, process peak " << process_peak() << " bytes\n";
  } catch (const cq::Error& e) {
    std::cerr << "error: " << e.what() << "\n";
    return e.kind == cq::ErrorKind::OutOfMemory ? 3 : 1;
  } catch (const std::exception& e) {
    std::cerr << "error: " << e.what() << "\n";
    return 1;
  }
}
