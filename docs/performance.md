# Where it loses and why

TPC-H at scale factor 1, 8 threads, no memory limit; same files, threads and results for both engines. Median and range of five runs. "Cold" means that the files were dropped from the operating system's cache first.

| Query | Files | cerberus-query, s | DuckDB 2.0.1, s | Ratio |
| --- | --- | --- | --- | --- |
| Q1 | warm | 0.187 (0.158–0.206) | 0.119 (0.107–0.149) | 1.6 |
| Q1 | cold | 0.248 (0.237–0.254) | 0.152 (0.130–0.169) | 1.6 |
| Q3 | warm | 0.135 (0.095–0.157) | 0.161 (0.144–0.169) | 0.8 |
| Q3 | cold | 0.193 (0.187–0.196) | 0.222 (0.201–0.233) | 0.9 |
| Q5 | warm | 0.158 (0.122–0.180) | 0.184 (0.161–0.201) | 0.9 |
| Q5 | cold | 0.210 (0.167–0.219) | 0.213 (0.209–0.229) | 1.0 |
| Q6 | warm | 0.064 (0.061–0.072) | 0.081 (0.058–0.099) | 0.8 |
| Q6 | cold | 0.098 (0.092–0.101) | 0.104 (0.080–0.106) | 0.9 |
| Q18 | warm | 0.287 (0.246–0.312) | 0.162 (0.151–0.216) | 1.8 |
| Q18 | cold | 0.329 (0.316–0.347) | 0.206 (0.193–0.253) | 1.6 |

These figures are derived from TPC-H, are not official TPC-H results and cannot be compared with those. Other programs, a browser among them, used 1.4 to 1.9 of the 16 hardware threads (recorded in every file of [bench/results](../bench/results)). Both engines ran alternately. Medians still move by 10 to 20% from one run to the next, and more for Q18: its ratio is 1.8 here and 1.2 in the measurement with memory limits below.

Without a memory limit DuckDB is faster on Q1 and Q18. On Q3, Q5 and Q6 the two are about even, with the files in the cache or not. The profiles below add up the time of each kind of operator on one thread, from `EXPLAIN ANALYZE` of both engines.

| Query | Engine | aggregate, ms | join, ms | scan, ms | other, ms |
| --- | --- | --- | --- | --- | --- |
| Q1 | cerberus-query | 679 | 0 | 270 | 108 |
| Q1 | DuckDB | 246 | 0 | 252 | 33 |
| Q3 | cerberus-query | 7 | 97 | 350 | 21 |
| Q3 | DuckDB | 3 | 33 | 354 | 1 |
| Q5 | cerberus-query | 2 | 213 | 332 | 8 |
| Q5 | DuckDB | 4 | 58 | 394 | 1 |
| Q6 | cerberus-query | 4 | 0 | 230 | 33 |
| Q6 | DuckDB | 0 | 0 | 241 | 6 |
| Q18 | cerberus-query | 627 | 92 | 323 | 4 |
| Q18 | DuckDB | 386 | 18 | 322 | 12 |

## Aggregation: Q1 and Q18

This is the largest gap: Q1 spends 2.8 times as long aggregating as DuckDB, Q18 1.6 times. Simple queries show where it goes:

| Query | Engine | aggregate, ms | join, ms | scan, ms | other, ms |
| --- | --- | --- | --- | --- | --- |
| `SELECT l_linenumber, count(*) FROM lineitem GROUP BY 1` | cerberus-query | 178 | 0 | 33 | 0 |
| `SELECT l_linenumber, count(*) FROM lineitem GROUP BY 1` | DuckDB | 87 | 0 | 24 | 18 |
| `SELECT l_returnflag, count(*) FROM lineitem GROUP BY 1` | cerberus-query | 273 | 0 | 36 | 0 |
| `SELECT l_returnflag, count(*) FROM lineitem GROUP BY 1` | DuckDB | 45 | 0 | 23 | 1 |
| `SELECT l_returnflag, l_linestatus, count(*) FROM lineitem GROUP BY 1, 2` | cerberus-query | 409 | 0 | 65 | 0 |
| `SELECT l_returnflag, l_linestatus, count(*) FROM lineitem GROUP BY 1, 2` | DuckDB | 168 | 0 | 35 | 1 |
| `SELECT l_linenumber, sum(l_quantity) FROM lineitem GROUP BY 1` | cerberus-query | 225 | 0 | 67 | 0 |
| `SELECT l_linenumber, sum(l_quantity) FROM lineitem GROUP BY 1` | DuckDB | 98 | 0 | 37 | 19 |
| `SELECT l_linenumber, sum(l_quantity), sum(l_tax), sum(l_discount), sum(l_extendedprice) FROM lineitem GROUP BY 1` | cerberus-query | 347 | 0 | 282 | 0 |
| `SELECT l_linenumber, sum(l_quantity), sum(l_tax), sum(l_discount), sum(l_extendedprice) FROM lineitem GROUP BY 1` | DuckDB | 94 | 0 | 171 | 17 |

- **Looking up the group costs more than the sums.** Two string keys take 409 ms for 6 million rows, about 70 ns per row, more than half of Q1's aggregation. Each row's keys are hashed, looked up in the table and compared with the stored group, one key column after the other, even if there are only four groups. DuckDB needs less for a string key than for an integer (45 and 87 ms), so it probably works with the codes of the Parquet dictionary. This engine decodes them to strings first.
- **Each further sum costs about 7 ns per row.** Sums are updated in the stored row of the group, in 128 bits with an overflow check, one row after the other.
- **Rows have one format for memory and disk.** A group is a block of bytes that can be written to a file at the moment memory runs out, without any further memory. That is what makes small limits work, and it costs an indirection for every value.

A profile of Q1 already led to one improvement: hashing and comparing short strings without library calls took it from 1.25 to 1.06 s on one thread. The next step would be to keep dictionary codes up to the aggregation.

## Joins: Q5

The joins of Q5 take 213 ms against 58 ms. The scan makes up most of the query in both engines, which hides much of it. This engine always builds a complete hash table from the smaller side and sends every row of the larger side through it. It does not pass what it learned from the build side down to the scan, so rows without a partner are decoded, hashed and looked up first.

## Small memory limits: Q18

![Time of Q18 as the memory limit shrinks](charts/limits-light.svg)

The time grows as the limit shrinks, because groups that do not fit are written to disk and merged later. Fewer threads can also run, as each needs memory of its own: four with 64 MiB, two with 32, one with 16 and 8. With 128 MiB both engines take about the same time (0.28 and 0.31 s). DuckDB with 8 threads fails at 64 MiB; with one thread, which needs less memory, it completes at 32 MiB, in 1.16 s against 0.75 s here, and fails at 16 MiB.

### Peak memory of the whole process

The limit covers the memory of the query, not the whole process. The program, its libraries, thread stacks and file metadata add up to about 13 MiB that do not shrink with it: a trivial query peaks at 10 MiB, and Q18 peaks 7 to 13 MiB above each limit from 64 MiB down. Files with many more columns or row groups have more metadata and add more. With 8 MiB for the query, plan for a process of about 20 MiB.

Peak resident memory of Q18 in MiB, median of five runs, as Linux reports it for the process (`VmHWM`). Both engines run as their own command line tool.

| Memory limit | cerberus-query, up to 8 threads | DuckDB 2.0.1, 8 threads | DuckDB 2.0.1, 1 thread |
| --- | --- | --- | --- |
| none, trivial query | 10 | 42 | 41 |
| none | 129 | 195 | 181 |
| 1024 MiB | 129 | 186 | 178 |
| 512 MiB | 129 | 201 | 175 |
| 256 MiB | 129 | 183 | 162 |
| 128 MiB | 118 | 144 | 131 |
| 64 MiB | 71 | 123 (out of memory) | 112 |
| 32 MiB | 43 | 66 (out of memory) | 78 |
| 16 MiB | 29 | 59 (out of memory) | 55 (out of memory) |
| 8 MiB | 20 | 53 (out of memory) | 52 (out of memory) |

"Out of memory" means that the query failed; the number is the peak until then. DuckDB's process is larger from the start (42 MiB for the trivial query), as it is a complete database. Its limit does not cover the whole process either.

## Threads

![Speedup from one thread to all](charts/threads-light.svg)

8 threads make the queries 3.3 to 5.8 times as fast on 8 cores. Q1, which mostly computes, gains the most. On Q18 both engines gain 3.5 times. Beyond that, threads share cores: 12 or 16 threads are at most 1.2 times as fast as 8, except on Q3 (1.6 times with 12, 1.3 with 16).

## Repeating it

`./reproduce.sh` measures everything again and redraws the charts. The tables come from `uv run --locked bench/charts.py --table`.
