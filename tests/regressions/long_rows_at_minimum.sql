-- Fuzz seed 100000977: new groups with long strings, taking the last memory
-- from each other, ran out of it at the stated minimum.
-- settings: --batch-size 2048 --threads 1
-- headroom 1.0
-- copy t0 ROW_GROUP_SIZE 2048, COMPRESSION zstd
CREATE OR REPLACE TABLE t0 (c0 BIGINT, c1 VARCHAR);
INSERT INTO t0 SELECT i % 700, repeat(chr(97 + (i % 26)::INTEGER), 1000) || i FROM range(3000) r(i);
-- query
SELECT c0 AS r0, c1 AS r1, max(c1) AS r2 FROM t0 GROUP BY 1, 2;
