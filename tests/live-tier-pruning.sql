-- Run with psql on the populated substrate. Use -v baseline=1 for the
-- pre-change receipt. Supply its multi-tier total as -v previous_scans=N
-- on the deployed candidate. Only the scan budget is expected to change.
\set ON_ERROR_STOP on
BEGIN ISOLATION LEVEL REPEATABLE READ READ ONLY;
SET LOCAL statement_timeout='8s';
SELECT current_database(), inet_server_addr(), current_setting('server_version'),
       extversion, pg_database_size(current_database()) FROM pg_extension WHERE extname='laplace';
-- Derive inputs before reading per-backend counters. Leaves may exist
-- only in the ROM, so exercise the path reader directly.
WITH sample AS MATERIALIZED (
  SELECT entity FROM physicality_t1 ORDER BY entity LIMIT 16384
)
SELECT ARRAY(SELECT laplace_cp_id(i) FROM generate_series(1,1000) i)
    || ARRAY(SELECT s.entity FROM sample s JOIN entity e ON e.id=s.entity
             WHERE e.mask & laplace_mask_field('upos') <> 0 ORDER BY s.entity LIMIT 1000) AS ids
\gset
SELECT array_agg(indexrelid ORDER BY indexrelid) AS pks,
       array_agg(pg_stat_get_xact_numscans(indexrelid) ORDER BY indexrelid) AS before
  FROM pg_index WHERE indisprimary AND indrelid IN
       (SELECT inhrelid FROM pg_inherits WHERE inhparent='physicality'::regclass)
\gset
SELECT * FROM laplace_scan_counters(true);
EXPLAIN (ANALYZE, BUFFERS, COSTS OFF, TIMING OFF)
  SELECT count(*) FROM laplace_physicalities(:'ids'::blake3[]);
WITH args AS (SELECT :'ids'::blake3[] AS ids),
     actual AS (SELECT p.* FROM args a, laplace_physicalities(a.ids) p),
     expected AS (SELECT i::bigint AS ordinal, ids[i] AS entity, 1::smallint AS tier
                  FROM args, generate_series(1001,2000) i),
     diff AS ((SELECT ordinal, entity, tier FROM actual EXCEPT ALL TABLE expected) UNION ALL
              (TABLE expected EXCEPT ALL SELECT ordinal, entity, tier FROM actual))
SELECT count(*) AS matched, md5(string_agg(entity::text, ',' ORDER BY ordinal)) AS digest,
       count(*)=1000 AND NOT EXISTS(TABLE diff) AS correct
  FROM actual
\gset
\echo mixed paths :matched digest :digest
\if :correct
\else
  DO $$ BEGIN RAISE EXCEPTION 'Mixed lookup changed the expected tier, ID or caller ordinal'; END $$;
\endif
SELECT * FROM laplace_scan_counters(false);
WITH scans AS (SELECT idx::regclass AS name, pg_stat_get_xact_numscans(idx) - n AS scans
               FROM unnest(:'pks'::oid[], :'before'::bigint[]) s(idx,n))
SELECT jsonb_object_agg(name::text,scans) AS scans,
       count(*)=9 AND bool_and((name='physicality_t1_pkey'::regclass)=(scans>0)) AS pruned FROM scans
\gset
\echo physicality PK index scans across plan and digest :scans
\if :{?baseline}
\elif :pruned
\else
  DO $$ BEGIN RAISE EXCEPTION 'Mixed lookup must probe just the t1 primary key'; END $$;
\endif
-- Cover common mixed positive tiers and repeated caller positions.
-- Compare the total PK work from the two runs, independently of GIN stats.
SELECT :'ids'::blake3[] || ARRAY(SELECT entity FROM physicality_t2 ORDER BY entity LIMIT 256)
       || ARRAY(SELECT entity FROM physicality_t3 ORDER BY entity LIMIT 128)
       || ARRAY(SELECT entity FROM physicality_t4 ORDER BY entity LIMIT 64)
       || ARRAY(SELECT entity FROM physicality_t5 ORDER BY entity LIMIT 32)
       || ARRAY(SELECT entity FROM physicality_t6 ORDER BY entity LIMIT 16)
       || ARRAY(SELECT entity FROM physicality_t7 ORDER BY entity LIMIT 8)
       || ARRAY(SELECT entity FROM physicality_t8plus ORDER BY entity LIMIT 4)
       || (:'ids'::blake3[])[998:1003] AS mixed
\gset
SELECT array_agg(pg_stat_get_xact_numscans(idx) ORDER BY idx) AS before
  FROM unnest(:'pks'::oid[]) s(idx)
\gset
SELECT * FROM laplace_scan_counters(true);
EXPLAIN (ANALYZE, BUFFERS, COSTS OFF, TIMING OFF)
  SELECT count(*) FROM laplace_physicalities(:'mixed'::blake3[]);
WITH args AS (SELECT :'mixed'::blake3[] AS ids),
     actual AS (SELECT p.* FROM args a, laplace_physicalities(a.ids) p),
     expected AS (SELECT i::bigint AS ordinal, ids[i] AS entity,
                    CASE WHEN i<=2000 OR i>2508 THEN 1 WHEN i<=2256 THEN 2 WHEN i<=2384 THEN 3
                         WHEN i<=2448 THEN 4 WHEN i<=2480 THEN 5 WHEN i<=2496 THEN 6
                         WHEN i<=2504 THEN 7 ELSE 8 END AS altitude
                  FROM args, generate_series(1001,2514) i WHERE i NOT BETWEEN 2509 AND 2511)
SELECT count(*) AS n, md5(string_agg(entity::text || '/' || tier, ',' ORDER BY ordinal)) AS hash,
       count(*)=1511 AND bool_and(entity IS NOT NULL AND tier IS NOT NULL AND altitude IS NOT NULL
           AND least(tier,8)=altitude) AS correct
  FROM actual FULL JOIN expected USING (ordinal,entity)
\gset
\echo mixed tiers :n digest :hash
\if :correct
\else
  DO $$ BEGIN RAISE EXCEPTION 'Multi-tier lookup lost or added a path or ordinal'; END $$;
\endif
SELECT * FROM laplace_scan_counters(false);
WITH scans AS (SELECT idx::regclass AS name, pg_stat_get_xact_numscans(idx) - n AS scans
               FROM unnest(:'pks'::oid[], :'before'::bigint[]) s(idx,n))
SELECT jsonb_object_agg(name::text,scans) AS scans, sum(scans) AS total
  FROM scans
\gset
\echo multi-tier PK index scans across plan and digest :total :scans
\if :{?previous_scans}
  SELECT :total * 3 <= :previous_scans AS reduced
  \gset
  \if :reduced
  \else
    DO $$ BEGIN RAISE EXCEPTION 'Multi-tier primary-key index scans did not fall by a factor of three'; END $$;
  \endif
\endif
ROLLBACK;
