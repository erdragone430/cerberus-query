# Limitations

## SQL

- One `SELECT` over Parquet files: `WHERE`, inner, left and right joins on equalities, `IN (SELECT column FROM …)` at the top level of `WHERE`, `GROUP BY`, `HAVING`, `DISTINCT`, `ORDER BY`, `LIMIT`, `OFFSET`; `count`, `sum`, `avg`, `min`, `max`.
- Not supported, and rejected with an error that names it: subqueries in `FROM` and other subqueries, `WITH`, `UNION` and the like, `FULL JOIN`, outer joins on anything but equalities and filters on the optional side, window functions, `CASE`, `LIKE`, `%`, string functions, `DISTINCT` inside an aggregate.
- Types: `BOOLEAN`, 32 and 64-bit integers, `DOUBLE`, `DECIMAL` up to 38 digits, `DATE`, `VARCHAR`. No timestamps, nested types, unsigned 64-bit integers or binary data; other columns of the same file stay usable.

## Results

- Sums and averages of `DOUBLE` columns depend on the order of addition, as in most engines, so their last digits can differ between settings. Everything else, decimals included, is exact and identical under any setting.
- `LIMIT` without `ORDER BY` reads its whole input, because the answer would otherwise depend on the settings.
- Integer arithmetic uses 64 bits, and decimals are compared exactly. DuckDB raises an error for 32-bit overflow, and rounds when it compares some decimals of different scale. In both cases the results differ on purpose.
- A filter pushed below a join is evaluated for rows the join would have removed. If it overflows on one of them, the query fails where a different plan would not.

## Memory

- The limit covers all memory whose size depends on data: hash tables, sorted runs, batches, decoded Parquet pages. It does not cover code, libraries, thread stacks, file metadata and the query plan: up to about 13 MiB on top of the limit ([measured](performance.md#peak-memory-of-the-whole-process)). A test compares the resident memory of the real process with the limit.
- Every query has a minimum, stated in the error message if the limit is lower. A row group's largest pages dominate it, so files with small pages need less.
- A single row or group larger than the limit fails with an error that says so.
- Spill files are not compressed, and need Linux (`O_TMPFILE`, or an unlinked file where the file system lacks it).

## Files

- Local Parquet files only, one per table.
- With `PARQUET_VERSION v2`, DuckDB 2.0.1 stores some `INTEGER` columns in a way that the Parquet reader of Arrow 26 rejects. The query then fails with a read error; it never returns wrong rows.

## Platform

- Linux on x86-64 with AVX2, GCC 13. Nothing else has been tested.
- One query at a time per memory budget: there is no budget shared between queries.
