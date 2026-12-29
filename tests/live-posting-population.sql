\set ON_ERROR_STOP on
\timing on
BEGIN ISOLATION LEVEL REPEATABLE READ READ ONLY;
SET LOCAL statement_timeout='55s';
SELECT current_database(), extversion FROM pg_extension WHERE extname='laplace';
-- The seed and every delta are checked against an independent MVCC scan.
-- Keep one snapshot across bounded index ranges, including the first and
-- last possible handle. Discover leaves so new tiers cannot be missed.
SET LOCAL laplace_audit.rows = '0';
WITH cuts AS (
    SELECT n, (lpad(to_hex(n),1,'0') || repeat('0',31))::blake3 AS key
    FROM generate_series(0,15,4) n
), spans AS (
    SELECT n,key,lead(key) OVER (ORDER BY n) AS stop FROM cuts
)
SELECT format(
  'SELECT %L AS leaf, %s AS prefix, count(*) AS actual,
          set_config(''laplace_audit.rows'',(current_setting(''laplace_audit.rows'')::bigint + count(*))::text,true)
     FROM ONLY %s WHERE entity >= %L::blake3 %s',
  p.relid,s.n,p.relid,s.key,
  CASE WHEN s.stop IS NULL THEN '' ELSE format('AND entity < %L::blake3',s.stop) END)
FROM pg_partition_tree('physicality') p CROSS JOIN spans s
WHERE p.isleaf ORDER BY p.relid,s.n
\gexec
SELECT current_setting('laplace_audit.rows')::bigint AS observed \gset
SELECT count(*)=3 AND bool_and(total=:observed AND df>=0 AND df<=total)
       AND min(total)=(SELECT sum(delta) FROM laplace_posting_population)
       AND laplace_publication_epoch()>=0 AS ok,
       min(total) AS normalization, array_agg(df ORDER BY ord) AS postings
  FROM laplace_salience(ARRAY[laplace_text_id('dog'),laplace_text_id('is'),laplace_text_id('dog')]) \gset
\echo visible :observed denominator :normalization df :postings
\if :ok
\else
DO $$ BEGIN RAISE EXCEPTION 'MVCC population and salience denominator differ'; END $$;
\endif
ROLLBACK;
