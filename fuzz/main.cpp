// Differential fuzzer. Each seed is one random database, query and set of
// configurations, checked against DuckDB.
#include <unistd.h>

#include <chrono>
#include <csignal>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <random>

#include "runner.h"

namespace {

volatile uint64_t current_seed = 0;

// A crash must name its seed too. Only async-signal-safe calls.
extern "C" void on_crash(int signal) {
  char text[96] = "\ncrash in seed ";
  size_t n = std::strlen(text);
  char digits[24];
  int d = 0;
  uint64_t s = current_seed;
  do digits[d++] = static_cast<char>('0' + s % 10);
  while (s /= 10);
  while (d > 0) text[n++] = digits[--d];
  text[n++] = '\n';
  [[maybe_unused]] const auto written = write(2, text, n);
  std::signal(signal, SIG_DFL);
  raise(signal);
}

int usage() {
  std::cerr << "usage: fuzz [--seed N] [--cases N] [--seconds S] [--save DIR] [--print]\n"
               "       fuzz --replay FILE...\n"
               "       fuzz --seed N --cases N --matrix FILE\n"
               "  --seed N     first seed (default: random, printed)\n"
               "  --cases N    number of consecutive seeds (default: 1 with --seed, else unlimited)\n"
               "  --seconds S  stop after S seconds\n"
               "  --save DIR   write shrunk failures there\n"
               "  --print      print each query\n"
               "  --matrix     run each case under every combination of threads, memory limit and batch\n"
               "               size instead of random ones, and write the counts as CSV\n"
               "  --replay     run scripts written by --save instead\n";
  return 2;
}

// Every setting for every case. A limit of 1 is the least the query accepts.
void print_totals(const cq::fuzz::Totals& totals, uint64_t failures) {
  std::cout << totals.cases << " cases, " << totals.runs << " runs compared (" << totals.nonempty << " with rows), " << totals.skipped
            << " cases skipped, " << totals.engine_overflow << " runs ended in overflow, " << failures << " failures\n"
            << totals.limited << " runs had a memory limit; " << totals.spilled << " spilled and completed, " << totals.out_of_memory
            << " ended out of memory, " << totals.io_errors << " in an injected I/O error; DuckDB ignored a LIMIT " << totals.lost_limits << " times, "
            << totals.lost_limits_unchecked << " of them without another answer to compare with" << std::endl;
}

int run_matrix(cq::fuzz::Runner& runner, uint64_t seed, uint64_t cases, const std::string& path) {
  std::ofstream out(path);
  out << "threads,limit,batch_size,queries,mismatches,out_of_memory,spilled\n";
  int bad = 0;
  std::vector<cq::fuzz::Case> all;
  for (uint64_t s = seed; s < seed + cases; ++s) all.push_back(cq::fuzz::generate(s));
  for (const uint32_t threads : {1u, 2u, 4u, 8u}) {
    for (const double limit : {0.0, 4.0, 1.5, 1.0}) {
      for (const uint32_t batch : {1u, 7u, 2048u}) {
        cq::fuzz::Totals totals;
        uint64_t mismatches = 0;
        for (auto& c : all) {
          c.configs.resize(1);
          c.configs[0] = {};
          c.configs[0].threads = threads;
          c.configs[0].batch_size = batch;
          c.headroom = {limit};
          if (const auto failure = runner.run(c, totals)) {
            ++mismatches;
            std::cout << "FAILURE: " << failure->message << "\n  " << cq::fuzz::to_string(failure->config) << "\n  " << c.sql() << std::endl;
          }
        }
        bad += mismatches > 0;
        out << threads << "," << limit << "," << batch << "," << totals.runs << "," << mismatches << "," << totals.out_of_memory << ","
            << totals.spilled << std::endl;
      }
    }
  }
  return bad == 0 ? 0 : 1;
}

}  // namespace

int main(int argc, char** argv) {
  using Clock = std::chrono::steady_clock;
  uint64_t seed = std::random_device{}() | uint64_t{std::random_device{}()} << 32;
  uint64_t cases = 0;
  double seconds = 0;
  std::string save, matrix;
  bool print = false;
  std::vector<std::string> scripts;
  for (int i = 1; i < argc; ++i) {
    const std::string arg = argv[i];
    if (arg == "--replay") {
      scripts.assign(argv + i + 1, argv + argc);
      cases = 1;
      break;
    }
    if (arg == "--print") {
      print = true;
      continue;
    }
    if (++i >= argc) return usage();
    if (arg == "--seed") {
      seed = std::stoull(argv[i]);
      if (cases == 0) cases = 1;
    } else if (arg == "--cases") cases = std::stoull(argv[i]);
    else if (arg == "--seconds") {
      seconds = std::stod(argv[i]);
      if (cases <= 1) cases = UINT64_MAX;
    } else if (arg == "--save") save = argv[i];
    else if (arg == "--matrix") matrix = argv[i];
    else return usage();
  }
  if (cases == 0) cases = UINT64_MAX;
#if !defined(__SANITIZE_ADDRESS__) && !defined(__SANITIZE_THREAD__)
  for (int s : {SIGSEGV, SIGABRT, SIGBUS, SIGFPE}) std::signal(s, on_crash);
#else
  (void)on_crash;
#endif

  const auto directory = std::filesystem::temp_directory_path() / ("cerberus-fuzz-" + std::to_string(getpid()));
  cq::fuzz::Runner runner(directory.string());
  cq::fuzz::Totals totals;
  if (!scripts.empty()) {
    int failed = 0;
    for (const auto& path : scripts) {
      std::ifstream in(path);
      std::string message = in ? "ok" : "cannot read it";
      failed += !in;
      if (in) {
        try {
          if (const auto f = runner.replay({std::istreambuf_iterator<char>(in), {}}, totals)) {
            message = f->message;
            ++failed;
          }
        } catch (const std::exception& e) {
          message = e.what();
          ++failed;
        }
      }
      std::cout << path << ": " << message << std::endl;
    }
    std::filesystem::remove_all(directory);
    print_totals(totals, static_cast<uint64_t>(failed));
    return failed == 0 ? 0 : 1;
  }
  std::cout << "first seed " << seed << std::endl;
  if (!matrix.empty()) {
    const int bad = run_matrix(runner, seed, cases, matrix);
    std::filesystem::remove_all(directory);
    return bad;
  }
  const auto start = Clock::now();
  uint64_t failures = 0;
  for (uint64_t k = 0; k < cases && failures < 5; ++k) {
    if (seconds > 0 && std::chrono::duration<double>(Clock::now() - start).count() > seconds) break;
    const uint64_t s = seed + k;
    current_seed = s;
    const auto c = cq::fuzz::generate(s);
    if (print) std::cout << s << ": " << c.sql() << std::endl;
    std::optional<cq::fuzz::Failure> failure;
    try {
      failure = runner.run(c, totals);
    } catch (const std::exception& e) {
      failure = cq::fuzz::Failure{"exception", e.what(), {}};
    }
    if (!failure) continue;
    ++failures;
    std::cout << "\nFAILURE in seed " << s << ": " << failure->message << "\n  settings: " << cq::fuzz::to_string(failure->config)
              << "\n  query: " << c.sql() << "\n  replay: " << argv[0] << " --seed " << s << "\nshrinking..." << std::endl;
    const auto small = runner.shrink(c, *failure, 60);
    const std::string script = to_script(small, *failure, s);
    std::cout << script << std::endl;
    if (!save.empty()) {
      std::filesystem::create_directories(save);
      std::ofstream(std::filesystem::path(save) / ("seed_" + std::to_string(s) + ".sql")) << script;
    }
  }
  std::filesystem::remove_all(directory);
  print_totals(totals, failures);
  return failures == 0 ? 0 : 1;
}
