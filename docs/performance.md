# Where it loses and why

TPC-H at scale factor 1, 8 threads, no memory limit; same files, threads and results for both engines. Median and range of five runs. "Cold" means that the files were dropped from the operating system's cache first.

| Query | Files | cerberus-query, s | DuckDB 2.0.1, s | Ratio |
| --- | --- | --- | --- | --- |
| Q1 | warm | 0.228 (0.213–0.244) | 0.141 (0.135–0.155) | 1.6 |
| Q1 | cold | 0.641 (0.301–0.913) | 0.361 (0.317–0.452) | 1.8 |
| Q3 | warm | 0.359 (0.312–0.406) | 0.406 (0.356–0.487) | 0.9 |
| Q3 | cold | 0.479 (0.420–0.525) | 0.381 (0.343–0.456) | 1.3 |
| Q5 | warm | 0.358 (0.322–0.410) | 0.340 (0.289–0.404) | 1.1 |
| Q5 | cold | 0.454 (0.427–0.468) | 0.434 (0.352–0.474) | 1.0 |
| Q6 | warm | 0.198 (0.155–0.244) | 0.198 (0.187–0.234) | 1.0 |
| Q6 | cold | 0.271 (0.214–0.294) | 0.231 (0.185–0.254) | 1.2 |
| Q18 | warm | 0.775 (0.686–1.090) | 0.511 (0.480–0.698) | 1.5 |
| Q18 | cold | 0.824 (0.734–0.933) | 0.532 (0.485–0.554) | 1.5 |

These figures are derived from TPC-H and are not official TPC-H results. They were measured while other programs kept the machine busy (the load average is in every file of [bench/results](../bench/results)). Both engines ran alternately, so the ratios mean more than the times, and differences of 10 to 20% mean nothing. Q1 warm ran in a quieter moment than the rest.

Without a memory limit DuckDB is faster on Q1 and Q18, and about even on Q3, Q5 and Q6. The profiles below add up the time of each kind of operator on one thread, from `EXPLAIN ANALYZE` of both engines.

| Query | Engine | aggregate, ms | join, ms | scan, ms | other, ms |
| --- | --- | --- | --- | --- | --- |
| Q1 | cerberus-query | 1408 | 0 | 502 | 195 |
| Q1 | DuckDB | 400 | 0 | 389 | 55 |
| Q3 | cerberus-query | 15 | 157 | 632 | 32 |
| Q3 | DuckDB | 6 | 55 | 571 | 2 |
| Q5 | cerberus-query | 4 | 463 | 655 | 15 |
| Q5 | DuckDB | 4 | 84 | 541 | 1 |
| Q6 | cerberus-query | 7 | 0 | 365 | 58 |
| Q6 | DuckDB | 0 | 0 | 418 | 8 |
| Q18 | cerberus-query | 1321 | 161 | 640 | 6 |
| Q18 | DuckDB | 718 | 32 | 624 | 28 |

## Aggregation: Q1 and Q18

This is the largest gap: Q1 spends 3.5 times as long aggregating as DuckDB, Q18 1.8 times. Simple queries show where it goes:

| Query | Engine | aggregate, ms | join, ms | scan, ms | other, ms |
| --- | --- | --- | --- | --- | --- |
| `SELECT l_linenumber, count(*) FROM lineitem GROUP BY 1` | cerberus-query | 282 | 0 | 49 | 0 |
| `SELECT l_linenumber, count(*) FROM lineitem GROUP BY 1` | DuckDB | 97 | 0 | 30 | 21 |
| `SELECT l_returnflag, count(*) FROM lineitem GROUP BY 1` | cerberus-query | 403 | 0 | 58 | 0 |
| `SELECT l_returnflag, count(*) FROM lineitem GROUP BY 1` | DuckDB | 39 | 0 | 28 | 1 |
| `SELECT l_returnflag, l_linestatus, count(*) FROM lineitem GROUP BY 1, 2` | cerberus-query | 805 | 0 | 132 | 0 |
| `SELECT l_returnflag, l_linestatus, count(*) FROM lineitem GROUP BY 1, 2` | DuckDB | 247 | 0 | 56 | 1 |
| `SELECT l_linenumber, sum(l_quantity) FROM lineitem GROUP BY 1` | cerberus-query | 376 | 0 | 100 | 0 |
| `SELECT l_linenumber, sum(l_quantity) FROM lineitem GROUP BY 1` | DuckDB | 138 | 0 | 68 | 22 |
| `SELECT l_linenumber, sum(l_quantity), sum(l_tax), sum(l_discount), sum(l_extendedprice) FROM lineitem GROUP BY 1` | cerberus-query | 528 | 0 | 449 | 0 |
| `SELECT l_linenumber, sum(l_quantity), sum(l_tax), sum(l_discount), sum(l_extendedprice) FROM lineitem GROUP BY 1` | DuckDB | 120 | 0 | 203 | 24 |

- **Looking up the group costs more than the sums.** Two string keys take 805 ms for 6 million rows, about 130 ns per row, more than half of Q1's aggregation. Each row's keys are hashed, looked up in the table and compared with the stored group, one key column after the other, even if there are only four groups. DuckDB needs less for a string key than for an integer (39 and 97 ms), so it probably works with the codes of the Parquet dictionary. This engine decodes them to strings first.
- **Each further sum costs about 8 ns per row.** Sums are updated in the stored row of the group, in 128 bits with an overflow check, one row after the other.
- **Rows have one format for memory and disk.** A group is a block of bytes that can be written to a file at the moment memory runs out, without any further memory. That is what makes small limits work, and it costs an indirection for every value.

A profile of Q1 already led to one improvement: hashing and comparing short strings without library calls took it from 1.91 to 1.70 s on one thread. The next step would be to keep dictionary codes up to the aggregation.

## Joins: Q5

The joins of Q5 take 463 ms against 84 ms. The scan makes up most of the query in both engines, which hides much of it. This engine always builds a complete hash table from the smaller side and sends every row of the larger side through it. It does not pass what it learned from the build side down to the scan, so rows without a partner are decoded, hashed and looked up first.

## Small memory limits: Q18

![Time of Q18 as the memory limit shrinks](charts/limits-light.svg)

The time grows as the limit shrinks, because groups that do not fit are written to disk and merged later. Fewer threads can also run, as each needs memory of its own: four with 64 MiB, two with 32, one with 16 and 8. With 128 MiB both engines take about the same time. DuckDB with 8 threads fails at 64 MiB; with one thread, which needs less memory, it completes at 32 MiB and fails at 16 MiB.

## Threads

![Speedup from one thread to all](charts/threads-light.svg)

8 threads make the queries 2.1 to 3.3 times as fast. Most of the machine was in use by other programs, so this says little about the engine alone: on Q18, DuckDB gained 2.4 times from 8 threads in the same session, this engine 2.2 times. An idle machine is needed to separate the two.

## Repeating it

`./reproduce.sh` measures everything again and redraws the charts. The tables come from `bench/charts.py --table`.
