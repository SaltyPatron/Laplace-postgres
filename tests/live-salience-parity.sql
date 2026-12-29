-- Read-only on a populated instance. Capture with -v baseline=1 and
-- replay using -v previous_digest=... while the source data is unchanged.
\set ON_ERROR_STOP on
\timing on
BEGIN ISOLATION LEVEL REPEATABLE READ READ ONLY;
SET LOCAL statement_timeout = '25s';
SELECT current_database(), inet_server_addr(), current_setting('server_version'), extversion
  FROM pg_extension WHERE extname = 'laplace';
SELECT laplace_text_id('What') a, laplace_text_id('dog') b, laplace_cp_id(32) gap,
       laplace_text_id('salience-missing-identity-6e3ac989c358b65f') absent \gset
SELECT ARRAY[:'a',:'gap',:'b',:'a',:'absent',:'b']::blake3[] ids \gset

-- Use the access method and ordinary heap visibility as an independent
-- oracle for direct GIN posting counts, including a repeated identity.
SELECT (SELECT count(*) FROM physicality WHERE path @> ARRAY[:'a'::blake3]) ca,
       (SELECT count(*) FROM physicality WHERE path @> ARRAY[:'b'::blake3]) cb,
       (SELECT count(*) FROM physicality WHERE path @> ARRAY[:'absent'::blake3]) cz \gset
WITH actual AS MATERIALIZED (
  SELECT * FROM laplace_prompt_salience(:'ids'::blake3[],NULL,'{}'::blake3[],true)
), expected AS (
  SELECT ord, id, df FROM unnest(:'ids'::blake3[],ARRAY[:ca,0,:cb,:ca,:cz,:cb]::bigint[])
    WITH ORDINALITY q(id,df,ord)
), diff AS (
  (SELECT ord,id,df FROM actual EXCEPT ALL TABLE expected)
  UNION ALL (TABLE expected EXCEPT ALL SELECT ord,id,df FROM actual)
)
SELECT md5(string_agg(row_to_json(s)::text,'|' ORDER BY ord)) digest,
       :ca > 0 AND :cb > 0 AND :cz = 0 AND NOT EXISTS (TABLE diff)
         AND min(loss_contrast) FILTER (WHERE id=:'a') = max(loss_contrast) FILTER (WHERE id=:'a')
         AND min(loss_contrast) FILTER (WHERE id=:'b') = max(loss_contrast) FILTER (WHERE id=:'b')
         AND bool_and(loss_contrast=0) FILTER (WHERE id IN (:'gap',:'absent'))
         AND abs(sum(salience)-1.0) < 1e-12 AS correct
  FROM actual s \gset
\echo source counts :ca :cb :cz digest :digest
\if :correct
\else
  DO $$ BEGIN RAISE EXCEPTION 'DF, loss, normalization or occurrence parity failed'; END $$;
\endif
SELECT * FROM laplace_scan_counters(true);
SELECT ord,id,df,loss_contrast FROM laplace_prompt_salience(
  ARRAY[:'absent',:'gap',:'absent']::blake3[],NULL,'{}'::blake3[],true);
SELECT gin_scans, postings_nominated, heap_visited,
       gin_scans=0 AND postings_nominated=0 AND heap_visited=0 AS pruned
  FROM laplace_scan_counters() \gset
\echo absent only scans :gin_scans nominations :postings_nominated visits :heap_visited
\if :{?baseline}
\else
  SELECT :'digest'=:'previous_digest' AND :'pruned'::boolean AS verified \gset
  \if :verified
  \else
    DO $$ BEGIN RAISE EXCEPTION 'Salience digest changed or absent-only loss scanned GIN'; END $$;
  \endif
\endif
ROLLBACK;
