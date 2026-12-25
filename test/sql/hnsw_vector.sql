SET enable_seqscan = off;

-- L2

CREATE TABLE t (val vector(3));
INSERT INTO t (val) VALUES ('[0,0,0]'), ('[1,2,3]'), ('[1,1,1]'), (NULL);
CREATE INDEX ON t USING hnsw (val vector_l2_ops);

INSERT INTO t (val) VALUES ('[1,2,4]');

SELECT * FROM t ORDER BY val <-> '[3,3,3]';
SELECT COUNT(*) FROM (SELECT * FROM t ORDER BY val <-> (SELECT NULL::vector)) t2;
SELECT COUNT(*) FROM t;

TRUNCATE t;
SELECT * FROM t ORDER BY val <-> '[3,3,3]';

DROP TABLE t;

-- inner product

CREATE TABLE t (val vector(3));
INSERT INTO t (val) VALUES ('[0,0,0]'), ('[1,2,3]'), ('[1,1,1]'), (NULL);
CREATE INDEX ON t USING hnsw (val vector_ip_ops);

INSERT INTO t (val) VALUES ('[1,2,4]');

SELECT * FROM t ORDER BY val <#> '[3,3,3]';
SELECT COUNT(*) FROM (SELECT * FROM t ORDER BY val <#> (SELECT NULL::vector)) t2;

DROP TABLE t;

-- cosine

CREATE TABLE t (val vector(3));
INSERT INTO t (val) VALUES ('[0,0,0]'), ('[1,2,3]'), ('[1,1,1]'), (NULL);
CREATE INDEX ON t USING hnsw (val vector_cosine_ops);

INSERT INTO t (val) VALUES ('[1,2,4]');

SELECT * FROM t ORDER BY val <=> '[3,3,3]';
SELECT COUNT(*) FROM (SELECT * FROM t ORDER BY val <=> '[0,0,0]') t2;
SELECT COUNT(*) FROM (SELECT * FROM t ORDER BY val <=> (SELECT NULL::vector)) t2;

DROP TABLE t;

-- L1

CREATE TABLE t (val vector(3));
INSERT INTO t (val) VALUES ('[0,0,0]'), ('[1,2,3]'), ('[1,1,1]'), (NULL);
CREATE INDEX ON t USING hnsw (val vector_l1_ops);

INSERT INTO t (val) VALUES ('[1,2,4]');

SELECT * FROM t ORDER BY val <+> '[3,3,3]';
SELECT COUNT(*) FROM (SELECT * FROM t ORDER BY val <+> (SELECT NULL::vector)) t2;

DROP TABLE t;

-- iterative

CREATE TABLE t (val vector(3));
INSERT INTO t (val) VALUES ('[0,0,0]'), ('[1,2,3]'), ('[1,1,1]'), (NULL);
CREATE INDEX ON t USING hnsw (val vector_l2_ops);

SET hnsw.iterative_scan = strict_order;
SET hnsw.ef_search = 1;
SELECT * FROM t ORDER BY val <-> '[3,3,3]';

SET hnsw.iterative_scan = relaxed_order;
SELECT * FROM t ORDER BY val <-> '[3,3,3]';

RESET hnsw.iterative_scan;
RESET hnsw.ef_search;
DROP TABLE t;

-- unlogged

CREATE UNLOGGED TABLE t (val vector(3));
INSERT INTO t (val) VALUES ('[0,0,0]'), ('[1,2,3]'), ('[1,1,1]'), (NULL);
CREATE INDEX ON t USING hnsw (val vector_l2_ops);

SELECT * FROM t ORDER BY val <-> '[3,3,3]';

DROP TABLE t;

-- unlogged LSG init fork

CREATE UNLOGGED TABLE t (val vector(3));
INSERT INTO t
	SELECT ARRAY[i, i * 2, i * 3] FROM generate_series(1, 1000) i;
CREATE INDEX ON t USING hnsw (val vector_l2_ops) WITH (use_lsg = true);

COPY (SELECT count(*) FROM (SELECT val FROM t ORDER BY val <-> '[3,3,3]' LIMIT 10) s) TO STDOUT;

DROP TABLE t;

-- options

CREATE TABLE t (val vector(3));
CREATE INDEX ON t USING hnsw (val vector_ip_ops) WITH (use_lsg = true);
CREATE INDEX ON t USING hnsw (val vector_cosine_ops) WITH (use_lsg = true);
CREATE INDEX ON t USING hnsw (val vector_l1_ops) WITH (use_lsg = true);
CREATE INDEX ON t USING hnsw (val vector_l2_ops) WITH (m = 1);
CREATE INDEX ON t USING hnsw (val vector_l2_ops) WITH (m = 101);
CREATE INDEX ON t USING hnsw (val vector_l2_ops) WITH (ef_construction = 3);
CREATE INDEX ON t USING hnsw (val vector_l2_ops) WITH (ef_construction = 1001);
CREATE INDEX ON t USING hnsw (val vector_l2_ops) WITH (m = 16, ef_construction = 31);
CREATE INDEX ON t USING hnsw (val vector_l2_ops) WITH (lsg_alpha = 0);
CREATE INDEX ON t USING hnsw (val vector_l2_ops) WITH (lsg_alpha = 'NaN');
CREATE INDEX ON t USING hnsw (val vector_l2_ops) WITH (lsg_alpha = -0.1);
CREATE INDEX ON t USING hnsw (val vector_l2_ops) WITH (lsg_alpha = 10.1);
CREATE INDEX ON t USING hnsw (val vector_l2_ops) WITH (lsg_top_k = 0);
CREATE INDEX ON t USING hnsw (val vector_l2_ops) WITH (lsg_top_k = 501);
CREATE INDEX ON t USING hnsw (val vector_l2_ops) WITH (use_lsg = invalid);

-- LSG minimum build size and distinct sampling elements

CREATE INDEX hnsw_lsg_empty_idx ON t USING hnsw (val vector_l2_ops) WITH (use_lsg = true);
COPY (SELECT to_regclass('hnsw_lsg_empty_idx') IS NULL) TO STDOUT;

INSERT INTO t SELECT ARRAY[i, i * 2, i * 3] FROM generate_series(1, 999) i;
CREATE INDEX hnsw_lsg_small_idx ON t USING hnsw (val vector_l2_ops) WITH (use_lsg = true);
COPY (SELECT to_regclass('hnsw_lsg_small_idx') IS NULL) TO STDOUT;

INSERT INTO t VALUES ('[1000,2000,3000]');
CREATE INDEX hnsw_lsg_valid_idx ON t USING hnsw (val vector_l2_ops) WITH (use_lsg = true);
DROP INDEX hnsw_lsg_valid_idx;
CREATE INDEX ON t USING hnsw (val vector_l2_ops) WITH (use_lsg = true, lsg_top_k = 100);

CREATE TABLE t_repeated (val vector(3));
INSERT INTO t_repeated SELECT '[1,2,3]' FROM generate_series(1, 1000);
CREATE INDEX hnsw_lsg_repeated_idx ON t_repeated USING hnsw (val vector_l2_ops) WITH (use_lsg = true);
COPY (SELECT to_regclass('hnsw_lsg_repeated_idx') IS NULL) TO STDOUT;
DROP TABLE t_repeated;

CREATE TABLE t_lsg_scale (val vector(1));
INSERT INTO t_lsg_scale SELECT ARRAY[i * 1e20] FROM generate_series(1, 1000) i;
CREATE INDEX ON t_lsg_scale USING hnsw (val vector_l2_ops) WITH (use_lsg = true);
DROP TABLE t_lsg_scale;

CREATE INDEX hnsw_lsg_min_idx ON t USING hnsw (val vector_l2_ops) WITH (use_lsg = true, lsg_alpha = 0.000001, lsg_top_k = 1);
CREATE INDEX hnsw_lsg_max_idx ON t USING hnsw (val vector_l2_ops) WITH (use_lsg = false, lsg_alpha = 10, lsg_top_k = 500);

COPY (SELECT reloptions = ARRAY['use_lsg=true', 'lsg_alpha=0.000001', 'lsg_top_k=1'] AS ok FROM pg_class WHERE relname = 'hnsw_lsg_min_idx') TO STDOUT;
COPY (SELECT reloptions = ARRAY['use_lsg=false', 'lsg_alpha=10', 'lsg_top_k=500'] AS ok FROM pg_class WHERE relname = 'hnsw_lsg_max_idx') TO STDOUT;

DROP INDEX hnsw_lsg_min_idx;
DROP INDEX hnsw_lsg_max_idx;

CREATE INDEX hnsw_native_options_idx ON t USING hnsw (val vector_l2_ops);
CREATE INDEX hnsw_lsg_options_idx ON t USING hnsw (val vector_l2_ops) WITH (use_lsg = true, lsg_alpha = 0.5, lsg_top_k = 10);
CREATE INDEX hnsw_lsg_defaults_idx ON t USING hnsw (val vector_l2_ops) WITH (use_lsg = true);

COPY (SELECT reloptions IS NULL AS ok FROM pg_class WHERE relname = 'hnsw_native_options_idx') TO STDOUT;
COPY (SELECT reloptions = ARRAY['use_lsg=true', 'lsg_alpha=0.5', 'lsg_top_k=10'] AS ok FROM pg_class WHERE relname = 'hnsw_lsg_options_idx') TO STDOUT;
COPY (SELECT reloptions = ARRAY['use_lsg=true'] AS ok FROM pg_class WHERE relname = 'hnsw_lsg_defaults_idx') TO STDOUT;

DROP INDEX hnsw_lsg_defaults_idx;

INSERT INTO t VALUES ('[1001,2002,3003]');
UPDATE t SET val = '[1002,2004,3006]' WHERE val = '[1001,2002,3003]';
DELETE FROM t WHERE val = '[500,1000,1500]';
VACUUM t;
REINDEX INDEX hnsw_lsg_options_idx;
COPY (SELECT count(*) FROM t) TO STDOUT;

DROP INDEX hnsw_lsg_options_idx;
ALTER INDEX hnsw_native_options_idx SET (use_lsg = true);
COPY (SELECT val FROM t ORDER BY val <-> '[1,1,1]' LIMIT 1) TO STDOUT;
REINDEX INDEX hnsw_native_options_idx;
COPY (SELECT val FROM t ORDER BY val <-> '[1,1,1]' LIMIT 1) TO STDOUT;
ALTER INDEX hnsw_native_options_idx SET (use_lsg = false);
COPY (SELECT val FROM t ORDER BY val <-> '[1,1,1]' LIMIT 1) TO STDOUT;
REINDEX INDEX hnsw_native_options_idx;
COPY (SELECT val FROM t ORDER BY val <-> '[1,1,1]' LIMIT 1) TO STDOUT;

SET use_lsg = true;

SHOW hnsw.ef_search;

SET hnsw.ef_search = 0;
SET hnsw.ef_search = 1001;

SHOW hnsw.iterative_scan;

SET hnsw.iterative_scan = on;

SHOW hnsw.max_scan_tuples;

SET hnsw.max_scan_tuples = 0;

SHOW hnsw.scan_mem_multiplier;

SET hnsw.scan_mem_multiplier = 0;
SET hnsw.scan_mem_multiplier = 1001;

DROP TABLE t;
