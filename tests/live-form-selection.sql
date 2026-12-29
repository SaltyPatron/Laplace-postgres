-- Compare the same form neighborhood before and after deployment. Capture
-- ordered IDs, not just a count. Both seeks and GiST must fill the result
-- even when the anchor or a lower-distance candidate is forbidden.
\set ON_ERROR_STOP on
BEGIN ISOLATION LEVEL REPEATABLE READ READ ONLY;
SET LOCAL statement_timeout='8s';
SELECT current_database(), inet_server_addr(), current_setting('server_version'),
       extversion, pg_database_size(current_database()) FROM pg_extension WHERE extname='laplace';
SELECT laplace_id('dog') AS anchor, laplace_coord('dog') AS coord
\gset
SELECT * FROM laplace_scan_counters(true);
EXPLAIN (ANALYZE, BUFFERS, COSTS OFF, TIMING OFF)
  SELECT * FROM laplace_hilbert_neighbors(:'coord',:'anchor',8,1::smallint);
EXPLAIN (ANALYZE, BUFFERS, COSTS OFF, TIMING OFF)
  SELECT * FROM laplace_knn4d(:'coord',8,false,1::smallint,1::smallint,:'anchor');
EXPLAIN (ANALYZE, BUFFERS, COSTS OFF, TIMING OFF)
  SELECT * FROM laplace_knn4d(:'coord',8,true,1::smallint,1::smallint,:'anchor');
WITH actual AS MATERIALIZED (
  SELECT 'hilbert' AS name,id,ordinality AS pos
  FROM laplace_hilbert_neighbors(:'coord',:'anchor',8,1::smallint) WITH ORDINALITY
  UNION ALL
  SELECT 'euclidean',id,ordinal FROM laplace_knn4d(:'coord',8,false,1::smallint,1::smallint,:'anchor')
  UNION ALL
  SELECT 'angular',id,ordinal FROM laplace_knn4d(:'coord',8,true,1::smallint,1::smallint,:'anchor')
), receipts AS (
  SELECT name, count(*)=count(DISTINCT a.id) AND count(*)=count(p.entity)
         AND count(*)=CASE WHEN name='hilbert' THEN 16 ELSE 8 END
         AND bool_and(a.id <> :'anchor'::blake3) AS complete,
         md5(string_agg(a.id::text, ',' ORDER BY pos)) AS digest
    FROM actual a LEFT JOIN physicality_t1 p ON p.entity=a.id GROUP BY name
)
SELECT count(*)=3 AND bool_and(complete) AS valid, jsonb_object_agg(name,digest) AS digests,
       md5(string_agg(digest,',' ORDER BY name COLLATE "C")) AS overall FROM receipts
\gset
\echo ranked IDs :digests overall :overall
\if :valid
\else
  DO $$ BEGIN RAISE EXCEPTION 'Form neighborhood lost members, direction, exclusion or tier'; END $$;
\endif
\if :{?previous_digest}
  SELECT :'overall'=:'previous_digest' AS parity
  \gset
  \if :parity
  \else
    DO $$ BEGIN RAISE EXCEPTION 'Ordered form candidate IDs changed'; END $$;
  \endif
\endif
SELECT * FROM laplace_scan_counters(false);
SELECT indexrelid::regclass,pg_stat_get_xact_numscans(indexrelid) AS scans
  FROM pg_index WHERE indisprimary AND indrelid IN
       (SELECT inhrelid FROM pg_inherits WHERE inhparent='physicality'::regclass)
 ORDER BY indexrelid::regclass::text;
ROLLBACK;
