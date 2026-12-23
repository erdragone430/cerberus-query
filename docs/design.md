# Design notes

Each decision, why it was made, and the alternative it beat.

## Execution

**Push-based pipelines.** A plan is cut into pipelines at the operators that must see all their input (aggregation, join build, sort). A pipeline is a chain of operators; the source pushes batches down the chain. State that a thread needs lives in a `LocalState`, everything shared in the operator.
*Alternative:* pull-based iterators. Simpler for `LIMIT`, but every operator would need its own answer to threads.

**One `Operator` interface for sources, operators and sinks**, with `push`, `flush`, `prepare_drain` and `drain`. Work that an operator holds back, such as join partitions on disk, is drained in numbered tasks, and so are the row groups of a scan.
*Alternative:* separate interfaces for sources and sinks. A join that spills is both, so the split does not hold.

**Batches of 2,048 rows with selection vectors.** A filter marks rows instead of copying them. A join on a unique key passes the probe columns through untouched. The batch size is an upper limit: a small memory limit reduces it to as little as 64.
*Alternative:* compacting after each filter. Better when little is left, but costs a copy of every column each time.

**A row format that can be moved.** Aggregation, join and sort keep rows as `[hash][size, flags][null bits][slots][strings]`, with strings as offsets inside the row. Writing a partition to disk is one `write` of memory that already exists, so it needs no memory at the moment there is none.
*Alternative:* columnar state. Faster to scan, but spilling needs a serialization step with buffers of its own.

## Memory

**One budget per query, and every reservation can be refused.** An operator that is refused writes something to disk and tries again. Arrow's allocations while decoding Parquet go through the same budget.
*Alternative:* a limit per operator, which has to be guessed in advance and wastes what others do not use.

**Guarantees.** Before a query starts, the engine measures what every pipeline needs to make progress: it constructs the per-thread state of each operator and adds a lower bound for the data-dependent part. The largest pipeline's need is guaranteed for the whole query, so a hash table kept for later cannot starve the pipelines in between. A query therefore either completes at its stated minimum or is rejected before it reads a row. The one exception is a single row or group larger than the budget, which is reported as such.
*Alternative:* asking running operators to give memory back. That needs cross-thread calls into operators in the middle of their work.

**Idle state gives way.** The hash table of a join that was built but not probed yet belongs to nobody at the moment. When a running operator is refused memory and holds less than such a table does, partitions of the table go to disk first. Before this rule, a small join built early kept all free memory, and the aggregation after it worked in 100 KiB: TPC-H Q18 at scale factor 0.3 spilled 61 MB instead of 22 MB with a limit of 8 MB.
*Alternative:* a fixed share per operator, which makes operators spill that would have fitted.

**The minimum includes the decoder.** Arrow keeps a decoded copy of each dictionary beside the page. Its size is not in the file footer, so the engine reads the page header of each dictionary to know what a scan needs.
*Alternative:* a padded estimate. It was too small for some files, and too large for most.

**One unlinked temporary file per query.** It has no name, so no crash or kill can leave it behind. Space is handed out by moving an offset, and is returned with `fallocate(PUNCH_HOLE)` as soon as a chunk was read. Chunks are linked through their headers, so a list on disk costs a few bytes of memory however long it is.
*Alternative:* one file per partition. With recursion that is thousands of files to create, name and clean up.

**Aggregation** keeps 16 hash partitions. When memory is refused, the largest goes to disk as partial states. At the end, partitions that were spilled are aggregated again, split by the next four bits of the hash, as deep as necessary.
*Alternative:* sorting partial states and merging runs. No recursion, but it pays for a sort even when the groups nearly fit.

**Joins** spill whole partitions of the build side, and the probe rows that belong to them follow. A partition that still does not fit is split again. If splitting does not help because most rows share a key, the join loads as much of the build side as fits and scans the probe side once per part. Probe rows that found a partner are flagged on disk, so left and semi joins stay correct across passes.
*Alternative:* failing on a key larger than memory. It is the clean error the design allowed for, but the fallback is short.

**Sort** writes sorted runs and merges them, in several passes if there are more runs than chunks fit in memory. For `LIMIT`, a heap keeps the best rows.

## Threads

**Morsels and stages.** The threads of a pipeline take row groups from a shared counter, so a slow row group delays nobody. When the source is used up, they pass through the operators together, one stage each: hand over what the thread holds, wait for the others, then share the operator's remaining work, such as merging partitions or joining those on disk. Nothing below an operator is finished before every thread is past it.
*Alternative:* a task graph over all pipelines. It could overlap pipelines, but then their memory needs add up, and the guarantee above would have to cover the sum.

**Thread-local first, partitioned merge after.** Every thread aggregates and partitions into memory of its own; the 16 partitions are then merged in parallel without locks. Sharing happens only per partition, never per row.
*Alternative:* one concurrent hash table, with a lock or an atomic operation per row, and no simple way to move part of it to disk.

**Fewer threads instead of failure.** Each thread needs buffers. If they would take more than half the limit, the engine first shrinks batches to 512 rows, then halves the threads, then shrinks batches further. A query with a very small limit therefore runs on one thread.
*Alternative:* keeping the threads and rejecting the query, which would tie the smallest possible limit to the machine.

**Errors.** The first exception is kept, the others stop at their next batch, all threads still meet at every stage, and the caller gets the first error.

## SQL and results

**The order is total.** Ties in `ORDER BY` are broken by all output columns, so `LIMIT` returns the same rows under any setting. `LIMIT` without `ORDER BY` reads its whole input for the same reason.
*Alternative:* stopping early, with an answer that depends on the settings.

**Decimals are scaled integers**, 64 bits up to 18 digits and 128 bits above. Sums are exact and do not depend on row order. Decimal comparisons are exact even when DuckDB rounds.
*Alternative:* doubles, whose sums change with the order of addition. For `DOUBLE` columns that is still so: their sums agree up to rounding.

**`libpg_query` parses, a binder restricts.** Whatever is not supported is rejected by name instead of being ignored.
*Alternative:* a grammar of our own.

## Optimizer

Filters move to the scans, scans read only the columns that are used, and row groups whose min/max statistics rule out a filter are skipped. The join order comes from dynamic programming over cardinality estimates based on Parquet statistics. Each rule can be turned off, which changes the plan but never the result. NaN is missing from Parquet statistics, so the upper bound of a `DOUBLE` column is not used.

## Testing

DuckDB is the reference. A fuzz case is a random database, query and set of configurations, all derived from one 64-bit seed; the distributions are written by hand, because those of the standard library differ between versions and would break old seeds. The fuzzer checks results, that tracked memory stays within the limit, that every query completes from its stated minimum on, and that no spill file is left. Unit tests, spill tests and fuzz cases also run under ThreadSanitizer, with an Arrow build that is instrumented too. Failing cases shrink to a script that can be replayed.
