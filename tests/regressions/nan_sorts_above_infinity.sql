-- Division by zero gives infinity and 0 / 0 NaN; NaN sorts above infinity.
-- settings: --batch-size 1
-- settings: --batch-size 2048 --memory-limit 700000
-- copy t0 ROW_GROUP_SIZE 2048
-- order 0 asc
CREATE OR REPLACE TABLE t0 (c0 DECIMAL(9,2), c1 DECIMAL(9,2));
INSERT INTO t0 VALUES (0, 0), (1, 0), (-1, 0), (NULL, 1), (3, 2);
-- query
SELECT c0 / c1 AS r0 FROM t0 ORDER BY r0 NULLS LAST;
