# Where it loses and why

TPC-H at scale factor 1, 8 threads, no memory limit; same files, threads and results for both engines. Median and range of five runs. "Cold" means that the files were dropped from the operating system's cache first.

| Query | Files | cerberus-query, s | DuckDB 2.0.1, s | Ratio |
| --- | --- | --- | --- | --- |
| Q1 | warm | 0.539 (0.527–0.620) | 0.323 (0.305–0.347) | 1.7 |
| Q1 | cold | 0.708 (0.691–0.730) | 0.334 (0.277–0.393) | 2.1 |
| Q3 | warm | 0.343 (0.326–0.417) | 0.380 (0.317–0.460) | 0.9 |
| Q3 | cold | 0.427 (0.411–0.501) | 0.378 (0.340–0.470) | 1.1 |
| Q5 | warm | 0.432 (0.386–0.478) | 0.370 (0.345–0.376) | 1.2 |
| Q5 | cold | 0.498 (0.470–0.519) | 0.361 (0.330–0.455) | 1.4 |
| Q6 | warm | 0.185 (0.166–0.200) | 0.198 (0.180–0.232) | 0.9 |
| Q6 | cold | 0.255 (0.220–0.309) | 0.197 (0.171–0.228) | 1.3 |
| Q18 | warm | 0.683 (0.623–0.690) | 0.497 (0.446–0.513) | 1.4 |
| Q18 | cold | 0.813 (0.727–1.004) | 0.531 (0.487–0.575) | 1.5 |

These figures are derived from TPC-H and are not official TPC-H results. They were measured while other programs kept the machine busy (the load average is in every file of [bench/results](../bench/results)). Both engines ran alternately, so the ratios mean more than the times, and differences of 10 to 20% mean nothing.

Without a memory limit DuckDB is faster on Q1 and Q18, and about even on Q3, Q5 and Q6 as long as the files are in the cache. The profiles below add up the time of each kind of operator on one thread, from `EXPLAIN ANALYZE` of both engines.

| Query | Engine | aggregate, ms | join, ms | scan, ms | other, ms |
| --- | --- | --- | --- | --- | --- |
| Q1 | cerberus-query | 1132 | 0 | 407 | 161 |
| Q1 | DuckDB | 358 | 0 | 371 | 52 |
| Q3 | cerberus-query | 12 | 133 | 501 | 29 |
| Q3 | DuckDB | 4 | 48 | 483 | 2 |
| Q5 | cerberus-query | 4 | 314 | 479 | 11 |
| Q5 | DuckDB | 5 | 76 | 480 | 1 |
| Q6 | cerberus-query | 6 | 0 | 299 | 45 |
| Q6 | DuckDB | 0 | 0 | 280 | 8 |
| Q18 | cerberus-query | 859 | 131 | 450 | 6 |
| Q18 | DuckDB | 501 | 25 | 429 | 20 |

## Aggregation: Q1 and Q18

This is the largest gap: Q1 spends 3.2 times as long aggregating as DuckDB, Q18 1.7 times. Simple queries show where it goes:

| Query | Engine | aggregate, ms | join, ms | scan, ms | other, ms |
| --- | --- | --- | --- | --- | --- |
| `SELECT l_linenumber, count(*) FROM lineitem GROUP BY 1` | cerberus-query | 250 | 0 | 44 | 0 |
| `SELECT l_linenumber, count(*) FROM lineitem GROUP BY 1` | DuckDB | 101 | 0 | 29 | 22 |
| `SELECT l_returnflag, count(*) FROM lineitem GROUP BY 1` | cerberus-query | 391 | 0 | 53 | 0 |
| `SELECT l_returnflag, count(*) FROM lineitem GROUP BY 1` | DuckDB | 38 | 0 | 26 | 1 |
| `SELECT l_returnflag, l_linestatus, count(*) FROM lineitem GROUP BY 1, 2` | cerberus-query | 641 | 0 | 101 | 0 |
| `SELECT l_returnflag, l_linestatus, count(*) FROM lineitem GROUP BY 1, 2` | DuckDB | 203 | 0 | 47 | 1 |
| `SELECT l_linenumber, sum(l_quantity) FROM lineitem GROUP BY 1` | cerberus-query | 310 | 0 | 90 | 0 |
| `SELECT l_linenumber, sum(l_quantity) FROM lineitem GROUP BY 1` | DuckDB | 125 | 0 | 52 | 23 |
| `SELECT l_linenumber, sum(l_quantity), sum(l_tax), sum(l_discount), sum(l_extendedprice) FROM lineitem GROUP BY 1` | cerberus-query | 523 | 0 | 430 | 0 |
| `SELECT l_linenumber, sum(l_quantity), sum(l_tax), sum(l_discount), sum(l_extendedprice) FROM lineitem GROUP BY 1` | DuckDB | 124 | 0 | 212 | 24 |

- **Looking up the group costs more than the sums.** Two string keys take 641 ms for 6 million rows, about 110 ns per row, more than half of Q1's aggregation. Each row's keys are hashed, looked up in the table and compared with the stored group, one key column after the other, even if there are only four groups. DuckDB needs less for a string key than for an integer (38 and 101 ms), so it probably works with the codes of the Parquet dictionary. This engine decodes them to strings first.
- **Each further sum costs about 12 ns per row.** Sums are updated in the stored row of the group, in 128 bits with an overflow check, one row after the other.
- **Rows have one format for memory and disk.** A group is a block of bytes that can be written to a file at the moment memory runs out, without any further memory. That is what makes small limits work, and it costs an indirection for every value.

A profile of Q1 already led to one improvement: hashing and comparing short strings without library calls took it from 1.91 to 1.70 s on one thread. The next step would be to keep dictionary codes up to the aggregation.

## Joins: Q5

The joins of Q5 take 314 ms against 76 ms. The scan makes up most of the query in both engines, which hides much of it. This engine always builds a complete hash table from the smaller side and sends every row of the larger side through it. It does not pass what it learned from the build side down to the scan, so rows without a partner are decoded, hashed and looked up first.

## Small memory limits: Q18

![Time of Q18 as the memory limit shrinks](charts/limits-light.svg)

The time grows as the limit shrinks, because groups that do not fit are written to disk and merged later. Fewer threads can also run, as each needs memory of its own: four with 64 MiB, two with 32, one with 16 and 8. With 128 MiB both engines take about the same time. DuckDB with 8 threads fails at 64 MiB; with one thread, which needs less memory, it completes at 32 MiB and fails at 16 MiB.

### Peak memory of the whole process

The limit covers the memory of the query, not the whole process. The program, its libraries, thread stacks and file metadata add about 13 MiB that do not shrink with it: a trivial query peaks at 11 MiB, and Q18 peaks 10 to 13 MiB above each limit from 64 MiB down. Files with many more columns or row groups have more metadata and add more. With 8 MiB for the query, plan for a process of about 21 MiB.

Peak resident memory of Q18 in MiB, median of five runs, as Linux reports it for the process (`VmHWM`). Both engines run as their own command line tool.

| Memory limit | cerberus-query, up to 8 threads | DuckDB 2.0.1, 8 threads | DuckDB 2.0.1, 1 thread |
| --- | --- | --- | --- |
| none, trivial query | 11 | 44 | 44 |
| none | 130 | 198 | 183 |
| 1024 MiB | 130 | 184 | 182 |
| 512 MiB | 129 | 200 | 182 |
| 256 MiB | 130 | 184 | 164 |
| 128 MiB | 121 | 152 | 134 |
| 64 MiB | 74 | 127 (out of memory) | 116 |
| 32 MiB | 43 | 68 (out of memory) | 81 |
| 16 MiB | 29 | 62 (out of memory) | 58 (out of memory) |
| 8 MiB | 21 | 55 (out of memory) | 55 (out of memory) |

"Out of memory" means that the query failed; the number is the peak until then. DuckDB's process is larger from the start (44 MiB for the trivial query), as it is a complete database. Its limit does not cover the whole process either.

## Threads

![Speedup from one thread to all](charts/threads-light.svg)

8 threads make the queries 1.8 to 3.1 times as fast. Most of the machine was in use by other programs, so this says little about the engine alone: on Q18, DuckDB gained 2.1 times from 8 threads in the same session, this engine 2.2 times. An idle machine is needed to separate the two.

## Repeating it

`./reproduce.sh` measures everything again and redraws the charts. The tables come from `bench/charts.py --table`.
