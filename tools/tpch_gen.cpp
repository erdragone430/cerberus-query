// Generates TPC-H tables as Parquet with DuckDB's tpch extension:
//   tpch_gen <scale factor> <directory>
#include <unistd.h>

#include <filesystem>
#include <iostream>

#include "support/reference.h"

int main(int argc, char** argv) {
  namespace fs = std::filesystem;
  if (argc != 3) {
    std::cerr << "usage: tpch_gen <scale factor> <directory>\n";
    return 2;
  }
  const fs::path target = argv[2];
  if (fs::exists(target)) return 0;
  fs::path tmp = target;
  tmp += ".tmp" + std::to_string(getpid());  // two builds may generate at the same time
  fs::create_directories(tmp);
  try {
    cq::ref::DuckDb db((tmp / "tpch.duckdb").string());
    db.run("SET memory_limit = '4GB'");
    db.run("INSTALL tpch");
    db.run("LOAD tpch");
    db.run("CALL dbgen(sf = " + std::string(argv[1]) + ")");
    for (const char* t : {"customer", "lineitem", "nation", "orders", "part", "partsupp", "region", "supplier"}) {
      db.run("COPY " + std::string(t) + " TO '" + (tmp / t).string() + ".parquet' (FORMAT parquet, COMPRESSION snappy)");
    }
  } catch (const std::exception& e) {
    std::cerr << "tpch_gen: " << e.what() << "\n";
    return 1;
  }
  fs::remove(tmp / "tpch.duckdb");
  fs::remove(tmp / "tpch.duckdb.wal");
  std::error_code taken;
  fs::rename(tmp, target, taken);
  if (taken) fs::remove_all(tmp);  // the other one was faster
  return fs::exists(target / "lineitem.parquet") ? 0 : 1;
}
