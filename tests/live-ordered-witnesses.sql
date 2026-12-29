\set ON_ERROR_STOP on
-- Exercise the populated desktop's ordered observations and their actual
-- source registrations. Record the identities before changing reachability.
BEGIN ISOLATION LEVEL REPEATABLE READ READ ONLY;
SET LOCAL statement_timeout='90s';
SELECT current_database(),extversion,probin FROM pg_extension e,pg_proc p
 WHERE e.extname='laplace' AND p.oid='laplace_highway_ready()'::regprocedure;
SELECT array_agg(witness ORDER BY witness) FILTER(WHERE name IS DISTINCT FROM 'Laplace Workspace') sources,
       array_agg(witness ORDER BY witness) FILTER(WHERE name='Laplace Workspace') workspace
  FROM laplace_witnesses_named() \gset
SELECT ARRAY[laplace_text_id('a'),laplace_text_id(' '),laplace_text_id('dog')] ids \gset
SELECT cardinality(:'sources'::blake3[]),cardinality(:'workspace'::blake3[]),
       laplace_compose(:'ids'::blake3[])=laplace_text_id('a dog') exact;
\timing on
SELECT array_agg(entity ORDER BY entity,tier) candidates,
       count(*) total,md5(string_agg(entity::text||'/'||tier,',' ORDER BY entity,tier)) all_ids
  FROM laplace_ordered_holders(:'ids'::blake3[],3,1::smallint,NULL) \gset
\echo all :total digest :all_ids
SELECT * FROM laplace_scan_counters(true);
SET LOCAL client_min_messages=debug1;
WITH accepted AS MATERIALIZED (
    SELECT entity,tier FROM laplace_ordered_holders(:'ids'::blake3[],3,1::smallint,:'sources'::blake3[])
)
SELECT array_agg(entity ORDER BY entity,tier) kept,
       count(*) admitted,md5(string_agg(entity::text||'/'||tier,',' ORDER BY entity,tier)) kept_ids
  FROM accepted \gset
\echo scoped :admitted digest :kept_ids
SELECT * FROM laplace_scan_counters(true);
WITH paths AS (
  SELECT :'candidates'::blake3[] || ARRAY(SELECT unnest(:'candidates'::blake3[]) ORDER BY 1 DESC) AS ids
)
SELECT array_agg(entity ORDER BY ordinal) =
       (:'kept'::blake3[] || ARRAY(SELECT unnest(:'kept'::blake3[]) ORDER BY 1 DESC))
       AND bool_and(entity=ids[ordinal]) AS repeated
 FROM paths,laplace_testified_entities(ids,:'sources'::blake3[]) \gset
SELECT * FROM laplace_scan_counters(true);
SELECT count(*) code_paths,md5(string_agg(ordinal::text||'/'||entity,',' ORDER BY ordinal)) code_ids
 FROM laplace_testified_entities(:'candidates'::blake3[],:'workspace'::blake3[]) \gset
\echo workspace :code_paths digest :code_ids repeated :repeated
-- Optional pre-change digests are compared in addition to the structural
-- assertions. The digests belong to a particular corpus, not a SQL version.
\if :{?previous_all}
SELECT :'previous_all'=:'all_ids' AND :'previous_kept'=:'kept_ids' AND
       :'previous_workspace'=:'code_ids' AS parity \gset
\if :parity
\else
DO $$BEGIN RAISE EXCEPTION 'Ordered observations or source membership changed'; END$$;
\endif
\endif
SELECT :'repeated'::bool AND :total>:admitted AND :admitted>0 AND :code_paths>0 AND
       NOT EXISTS (SELECT FROM laplace_testified_entities(:'candidates'::blake3[],'{}'))
       AS valid \gset
\if :valid
\else
DO $$BEGIN RAISE EXCEPTION 'Witness coverage, occurrence order or empty scope mismatch'; END$$;
\endif
ROLLBACK;
