# cerberus-query

**A SQL engine for Parquet files that returns the same result under any memory limit, thread count or batch size, or a clean out-of-memory error, checked against DuckDB on random queries.**

The exception: sums and averages of `DOUBLE` columns can differ in their last digits between settings ([limitations](docs/limitations.md#results)). About even with DuckDB on Q3, Q5 and Q6, slower on Q1 and Q18 ([where it loses and why](docs/performance.md)).

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/charts/limits-dark.svg">
  <img src="docs/charts/limits-light.svg" alt="Time of TPC-H query 18 as the memory limit shrinks, for this engine and DuckDB">
</picture>

```
./reproduce.sh          # dependencies, build, tests, data, benchmarks, charts; every result is checked against DuckDB
./demo.sh               # one query with 1 GB and with 8 MB: same bytes, peak memory, spilled bytes
```

[Design notes](docs/design.md) · [Limitations](docs/limitations.md)

---

It is written in C++20 from the memory manager up: every hash table, sorted run and decoded page asks one budget for memory, every request can be refused, and an operator that is refused moves a partition to disk and continues. `libpg_query` parses the SQL and Arrow decodes Parquet pages; binder, optimizer, operators, scheduler and spilling are part of this repository.

```
$ build/release/cerberus --data data/tpch-sf0.3 --memory-limit 8MB --threads 2 \
    "SELECT l_orderkey, sum(l_quantity) AS q FROM lineitem GROUP BY 1 ORDER BY q DESC LIMIT 3"
l_orderkey|q
1263015|320.00
1544643|320.00
502886|312.00
3 rows, 0.196647 s, 2 threads, peak memory 8001168 bytes, spilled 14385112 bytes, process peak 22511616 bytes
```

`EXPLAIN` shows the plan, `EXPLAIN ANALYZE` adds rows, time, peak memory and spilled bytes per operator. `cerberus --help` lists the options, and `include/cerberus/engine.h` is the C++ interface.

## How it is checked

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/charts/matrix-dark.svg">
  <img src="docs/charts/matrix-light.svg" alt="Random queries checked against DuckDB for every combination of threads, memory limit and batch size">
</picture>

- A fuzzer makes a random database and query from one number, runs it with random threads, limits, batch sizes, optimizer rules and injected disk errors, and compares with DuckDB. `build/release/fuzz --seed N` repeats a case; failures shrink to a script. The scripts of past failures are in [tests/regressions](tests/regressions).
- The last long run, on commit `05b4853` (4 × 9 minutes, `--seconds 540`, seeds from 610000000, 620000000, 630000000 and 640000000) compared 19,047 runs of 7,347 cases and found no difference. 14,116 had a memory limit: 3,047 of them spilled and completed, 1,070 (7.6%) ended in a clean out-of-memory error.
- Every query states the least memory it needs. The fuzzer fails if one runs out of memory above that.
- The tests refuse the nth memory reservation and break the nth byte written to disk, and expect the right result or a clean error, with no memory and no file left behind.
- Everything also runs with AddressSanitizer, UndefinedBehaviorSanitizer and ThreadSanitizer: `scripts/ci.sh release|asan|tsan`.

## Memory

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/charts/trace-dark.svg">
  <img src="docs/charts/trace-light.svg" alt="Tracked and resident memory and spilled bytes while query 18 runs">
</picture>

The limit covers the memory of the query. The process itself adds up to about 13 MiB: with a limit of 8 MiB, query 18 peaks at 20 MiB. Each thread needs memory of its own, so small limits also mean fewer threads: with up to 8 allowed, query 18 runs on 4 at 64 MiB, 2 at 32 MiB and one at 16 and 8 MiB. [Peak memory at every limit, next to DuckDB](docs/performance.md#peak-memory-of-the-whole-process).

## Optimizer

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/charts/rules-dark.svg">
  <img src="docs/charts/rules-light.svg" alt="Time of TPC-H query 5 with each optimizer rule turned off">
</picture>

Row group skipping changes nothing here: TPC-H orders are not sorted by date, so every row group may hold matching rows. A filter on `l_orderkey < 100000` reads 1 of 49.

## Threads

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/charts/threads-dark.svg">
  <img src="docs/charts/threads-light.svg" alt="Speedup of five TPC-H queries from one thread to all, against ideal scaling">
</picture>

The numbers behind the charts are in [bench/results](bench/results), with hardware, versions, settings and compiler flags. They are derived from TPC-H, are not official TPC-H results and cannot be compared with those.

## Build

Linux on x86-64 with AVX2, and 3 GB of free disk space. On Ubuntu 24.04:

```
sudo apt-get update && sudo apt-get install -y g++ cmake make curl git ca-certificates
curl -LsSf https://astral.sh/uv/install.sh | sh      # uv 0.12.13 or newer; open a new shell afterwards
```

Elsewhere, GCC 13 and CMake 3.28 or newer; only GCC 13 is tested. `./reproduce.sh` first checks all of this and lists what is missing; it installs nothing on the system. The dependencies go into `.deps`, and [uv](https://docs.astral.sh/uv/) fetches the Python and DuckDB versions of [uv.lock](uv.lock) for the benchmark scripts, so the system's Python is not used.

Or with Docker alone, which has everything:

```
docker build -t cerberus-query .                     # builds and runs the tests
docker run --name cerberus cerberus-query ./reproduce.sh
docker cp cerberus:/src/docs/charts charts           # and /src/bench/results
```

Step by step, without the benchmarks:

```
scripts/build_deps.sh release      # pinned Arrow, DuckDB, libpg_query, doctest; checksums verified
cmake --preset release && cmake --build --preset release -j
ctest --preset release
```

## License

[MIT](LICENSE). The queries in `bench/queries` come from DuckDB and keep [its notice](bench/queries/LICENSE). The libraries that `scripts/build_deps.sh` downloads are not part of this repository and have licenses of their own.
