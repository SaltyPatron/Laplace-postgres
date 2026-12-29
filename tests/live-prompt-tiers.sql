\set ON_ERROR_STOP on
-- Compare a populated observation, its overlapping windows and its actual
-- containers. Discover parent handles from the path index. Membership in
-- one of these containers does not by itself establish any factual claim.
BEGIN ISOLATION LEVEL REPEATABLE READ READ ONLY;
SET LOCAL statement_timeout='12s';
SELECT current_database(),current_setting('server_version'),e.extversion,p.probin
FROM pg_extension e,pg_proc p WHERE e.extname='laplace' AND p.oid='laplace_highway_ready()'::regprocedure;
SELECT ARRAY[laplace_text_id('What'),laplace_cp_id(32),laplace_text_id('is'),laplace_cp_id(32),
             laplace_cp_id(97),laplace_cp_id(32),laplace_text_id('dog'),laplace_cp_id(63)] ids
\gset
SELECT laplace_text_id('What is a dog?') prompt,laplace_text_id('a dog') phrase,
       laplace_text_id('is a dog') longer,laplace_text_id('dog') word
\gset
WITH packed AS MATERIALIZED (
    SELECT ordinal,entity,tier,laplace_parts(path) parts FROM laplace_physicalities(
        ARRAY[laplace_cp_id(97),laplace_cp_id(32),:'word'::blake3,:'phrase'::blake3,
              :'longer'::blake3,:'prompt'::blake3,:'phrase'::blake3])
), expected(ordinal,entity,tier,parts) AS (
    VALUES (3,:'word'::blake3,1,ARRAY[laplace_cp_id(100),laplace_cp_id(111),laplace_cp_id(103)]),
           (4,:'phrase'::blake3,2,(:'ids'::blake3[])[5:7]),
           (5,:'longer'::blake3,2,(:'ids'::blake3[])[3:7]),
           (6,:'prompt'::blake3,2,:'ids'::blake3[]),
           (7,:'phrase'::blake3,2,(:'ids'::blake3[])[5:7])
), diff AS (
    (TABLE packed EXCEPT ALL TABLE expected) UNION ALL (TABLE expected EXCEPT ALL TABLE packed)
)
SELECT laplace_cp_id(97)=laplace_text_id('a') AND laplace_cp_id(32)=laplace_text_id(' ')
       AND NOT EXISTS(TABLE diff) AND bool_and(entity=laplace_compose(parts)) AS exact
FROM packed \gset
SELECT array_agg(tier ORDER BY ord) AS tiers,
       array_agg(tier ORDER BY ord)=ARRAY[1,0,1,0,0,0,1,0]::smallint[]
       AND array_agg(id ORDER BY ord)=:'ids'::blake3[] AS resolved
FROM laplace_prompt_salience(:'ids'::blake3[],NULL,'{}',true,array_fill(0,ARRAY[8]),true) \gset
WITH parents AS MATERIALIZED (
    SELECT entity,tier,laplace_parts(path) parts FROM physicality_t3
    WHERE path && ARRAY[:'prompt'::blake3]
), verified AS (
    SELECT *,array_position(parts,:'prompt'::blake3) at FROM parents
)
SELECT count(*) AS ancestors,count(*)>0 AND bool_and(tier=3 AND at IS NOT NULL) AS contained,
       array_agg(entity ORDER BY entity) AS trunks,array_agg(at ORDER BY entity) AS ordinals
FROM verified \gset
\echo tiers :tiers packed :exact resolved :resolved T3 :ancestors ids :trunks positions :ordinals
SELECT :'exact'::bool AND :'resolved'::bool AND :'contained'::bool AS valid \gset
\if :valid
\else
DO $$BEGIN RAISE EXCEPTION 'Lost a codepoint, occurrence, ordered window or containing path'; END$$;
\endif
ROLLBACK;
