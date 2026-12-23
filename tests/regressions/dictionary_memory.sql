-- Fuzz seeds 200002362 and 200001394: with a limit of exactly the stated
-- minimum, decoding a chunk that is mostly dictionary ran out of memory.
-- settings: --batch-size 2048 --threads 1
-- headroom 1.0
-- copy t0 ROW_GROUP_SIZE 100000, COMPRESSION zstd, DICTIONARY_SIZE_LIMIT 50000
CREATE OR REPLACE TABLE t0 (c0 BIGINT, c1 VARCHAR);
INSERT INTO t0 SELECT i % 7, repeat('z', 100) || (i % 6000) FROM range(30000) r(i);
-- query
SELECT count(c1) AS r0 FROM t0 WHERE c0 = 3;
