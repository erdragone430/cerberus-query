-- For the fuzzer itself, not for the engine: DuckDB 2.0.1 returns two rows for
-- this LIMIT 1, and without its optimizer it computes the unused column, which
-- overflows. So there is no answer to compare with, and the fuzzer must go on
-- with the optimizer turned on again.
CREATE OR REPLACE TABLE t0 (a BIGINT);
CREATE OR REPLACE TABLE t1 (b BIGINT);
INSERT INTO t0 VALUES (1), (2);
-- query
SELECT a FROM (SELECT a, a + 9223372036854775807 AS unused FROM t0) x LEFT JOIN t1 ON b > 0 LIMIT 1;
