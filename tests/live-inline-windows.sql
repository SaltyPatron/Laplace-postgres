-- A populated T3 claim contains a relation-object interval with no
-- independent physicality. Every expected vote comes from attestation.
\set ON_ERROR_STOP on
\timing on
BEGIN ISOLATION LEVEL REPEATABLE READ READ ONLY;
SET LOCAL statement_timeout='12s';
SELECT current_database(),current_setting('server_version'),e.extversion,p.probin
FROM pg_extension e,pg_proc p WHERE e.extname='laplace' AND p.oid='laplace_highway_ready()'::regprocedure;
SELECT '6f5c3c498b859855e4b755afaed71d1e'::blake3 AS claim \gset
SELECT (laplace_parts(path))[2] AS a,(laplace_parts(path))[3] AS b
FROM physicality_t3 WHERE entity=:'claim' AND cardinality(laplace_parts(path))=3
   AND (laplace_parts(path))[1]=laplace_text_id('dog')
\gset
SELECT ARRAY[:'a'::blake3,:'b'::blake3] f,
       ARRAY[:'b'::blake3,:'a'::blake3] r,ARRAY[:'a'::blake3,laplace_cp_id(32),:'b'::blake3] g
\gset
WITH carrying AS MATERIALIZED (
    SELECT entity,laplace_parts(path) parts FROM physicality WHERE path @> :'f'::blake3[]
)
SELECT count(*)=1 AND bool_and(entity=:'claim'::blake3 AND parts[2:3]=:'f'::blake3[]) AND
       NOT EXISTS(SELECT FROM physicality WHERE entity IN
         (laplace_compose(:'f'::blake3[]),laplace_compose(:'r'::blake3[]),laplace_compose(:'g'::blake3[]))) AS sole
FROM carrying
\gset
WITH v AS (
    SELECT t.witness,coalesce(t.trust,w.trust) trust,t.games,t.score FROM attestation t
    LEFT JOIN attestation w ON w.witness=t.witness AND w.claim=t.witness
    WHERE t.claim=:'claim' AND t.witness<>t.claim
)
SELECT count(*)>=2 AND bool_and(score=games AND trust>0) AS positive,
       -sum(trust)/(sum(trust)+1) AS expected,
       (array_agg(witness ORDER BY witness))[1] AS source,
       (array_agg(-trust/(trust+1) ORDER BY witness))[1] AS expected_scoped
FROM v
\gset
\echo source :claim pair :f unscoped :expected one_witness :expected_scoped
SELECT :'sole'::boolean AND :'positive'::boolean AS ok
\gset
\if :ok
\else
    DO $$ BEGIN RAISE EXCEPTION 'The populated directional witness premise changed'; END $$;
\endif
\if :{?baseline}
\else
SET LOCAL client_min_messages=debug1;
WITH pos AS MATERIALIZED (
    SELECT * FROM laplace_prompt_salience(:'f'::blake3[]||:'r'::blake3[]||:'g'::blake3[]||:'f'::blake3[],
           NULL,'{}',true,ARRAY[0,0,1,1,2,2,2,3,3],true)
), scoped AS MATERIALIZED (
    SELECT * FROM laplace_prompt_salience(:'f'::blake3[],ARRAY[:'source'::blake3],'{}',true,ARRAY[0,0],true)
), denied AS MATERIALIZED (
    SELECT * FROM laplace_prompt_salience(:'f'::blake3[],'{}','{}',true,ARRAY[0,0],true)
), refused AS MATERIALIZED (
    SELECT * FROM laplace_prompt_salience(:'f'::blake3[],NULL,ARRAY[:'a'::blake3],true,ARRAY[0,0],true)
)
SELECT count(*)=9 AND count(distinct ord)=9 AND
       bool_and(CASE WHEN ord IN (1,2,8,9) THEN abs(loss_contrast-(:expected))<1e-12 ELSE loss_contrast=0 END)
       AND (SELECT count(*)=2 AND bool_and(abs(loss_contrast-(:expected_scoped))<1e-12) FROM scoped)
       AND (SELECT count(*)=2 AND bool_and(loss_contrast=0) FROM denied)
       AND (SELECT count(*)=2 AND bool_and(loss_contrast=0) FROM refused) AS passed,
       array_agg(loss_contrast ORDER BY ord) AS projection FROM pos
\gset
\echo inline :projection correct :passed
\if :passed
\else
    DO $$ BEGIN RAISE EXCEPTION 'Incorrect interval orientation, separator, repeat, refusal or scope'; END $$;
\endif
\endif
ROLLBACK;
