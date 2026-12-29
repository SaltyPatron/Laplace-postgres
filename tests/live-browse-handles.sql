-- Compute membership and prefix position directly from live trajectories.
-- Use -v baseline=1 for the source side on a pre-upgrade installation.
\set ON_ERROR_STOP on
\timing on
BEGIN ISOLATION LEVEL REPEATABLE READ READ ONLY;
SET LOCAL statement_timeout='90s';
SELECT current_database(),e.extversion,p.probin FROM pg_extension e,pg_proc p
 WHERE e.extname='laplace' AND p.oid='laplace_highway_ready()'::regprocedure;
SELECT laplace_text_id('dog') AS root, laplace_text_id('a dog') AS phrase,
       laplace_text_id('What is a dog?') AS question, laplace_cp_id(97) AS leaf
\gset
-- Cost the parent before pruning. A partitioned GIN index has no storage.
EXPLAIN (COSTS OFF) SELECT entity FROM physicality
WHERE path @> ARRAY[:'question'::blake3] LIMIT 1;
-- Join costing also requests estimates against partitioned parent indexes.
EXPLAIN (COSTS OFF) SELECT p.entity FROM physicality p JOIN consensus c ON c.claim=p.entity
WHERE p.path @> ARRAY[:'question'::blake3] LIMIT 1;
WITH source AS MATERIALIZED (
    SELECT entity,tier,0::smallint AS kind FROM physicality WHERE entity=:'root'::blake3
    UNION ALL
    SELECT entity,tier,(CASE WHEN (laplace_parts(path))[1]=:'root'::blake3 THEN 2 ELSE 4 END)::smallint
    FROM physicality WHERE path @> ARRAY[:'root'::blake3] AND entity<>:'root'::blake3
), standings AS MATERIALIZED (
    SELECT * FROM laplace_standings(ARRAY(SELECT entity FROM source))
), ranked AS (
    SELECT entity,tier,kind,row_number() OVER (ORDER BY kind,
           (rating-1500.0)/173.7178-2*deviation/173.7178 DESC NULLS LAST,
           matches DESC NULLS LAST,tier,entity) pos FROM source LEFT JOIN standings ON claim=entity
)
SELECT count(*) AS total, count(*) FILTER (WHERE kind=2) AS prefixes,
       array_agg(ROW(entity,tier,kind)::text ORDER BY pos) FILTER (WHERE pos<=20) AS expected,
       md5(string_agg(entity::text,',' ORDER BY pos) FILTER (WHERE pos<=20)) AS digest
FROM ranked
\gset
\echo ranked :total prefixes :prefixes digest :digest
SELECT :'leaf'::blake3=laplace_text_id('a') AND
    EXISTS(SELECT FROM physicality_t1 WHERE entity=:'root'::blake3 AND
        laplace_parts(path)=ARRAY[laplace_cp_id(100),laplace_cp_id(111),laplace_cp_id(103)]) AND
    EXISTS(SELECT FROM physicality_t2 WHERE entity=:'phrase'::blake3 AND
        laplace_parts(path)=ARRAY[:'leaf'::blake3,laplace_cp_id(32),:'root'::blake3]) AND
    EXISTS(SELECT FROM physicality_t3 WHERE path @> ARRAY[:'question'::blake3]) AND
    :total>20 AND :prefixes>0 AS covered
\gset
\if :covered
\else
    DO $$ BEGIN RAISE EXCEPTION 'Missing live source paths for tier or ranking checks'; END $$;
\endif
\if :{?baseline}
    \echo Reference data only. Binary pages not exercised.
\else
    WITH q AS (
        SELECT * FROM laplace_browse_entities(NULL,NULL,:'root'::blake3,20,0,20,
            NULL,NULL,true,NULL,NULL,NULL) WITH ORDINALITY
    )
    SELECT array_agg(ROW(id,tier,match_kind)::text ORDER BY ordinality)=:'expected'::text[]
      AND bool_and(total_count=:total AND truncated AND matched_id=:'root'::blake3
        AND path_mask IS NOT NULL AND entity_mask IS NOT NULL) AS ranked_ok FROM q
    \gset
    SELECT hilbert FROM entity WHERE id=:'phrase'::blake3 \gset
    WITH form AS (
        SELECT * FROM laplace_named_entities(ARRAY[2]::smallint[],NULL,NULL,20,0,20,
            NULL,NULL,false,NULL,:hilbert,:hilbert)
    )
    SELECT count(*)=1 AS form_ok FROM form WHERE id=:'phrase'::blake3 AND tier=2
    \gset
    SELECT count(*)=1 AS leaf_ok FROM laplace_named_entities(ARRAY[0]::smallint[],NULL,
        :'leaf'::blake3,1,0,1,NULL,NULL,false,NULL,NULL,NULL)
        WHERE tier=0 AND path_mask IS NULL AND id=:'leaf'::blake3
    \gset
    SELECT count(*)=1 AND bool_and(total_count=:total AND NOT truncated AND id IS NULL
        AND matched_id IS NULL AND tier IS NULL AND path_mask IS NULL) AS count_ok
    FROM laplace_browse_entities(NULL,NULL,:'root'::blake3,0,0,0,NULL,NULL,true,NULL,NULL,NULL)
    \gset
    SELECT count(*)=1 AND bool_and(total_count=:total AND truncated AND id IS NULL) AS exhausted_ok
    FROM laplace_browse_entities(NULL,NULL,:'root'::blake3,1,20,20,NULL,NULL,true,NULL,NULL,NULL)
    \gset
    SELECT :'ranked_ok'::boolean AND :'form_ok'::boolean AND :'leaf_ok'::boolean
      AND :'count_ok'::boolean AND :'exhausted_ok'::boolean AS complete
    \gset
    \if :complete
    \else
        DO $$ BEGIN RAISE EXCEPTION 'Binary ranking, range, tier or mask mismatch'; END $$;
    \endif
\endif
ROLLBACK;
